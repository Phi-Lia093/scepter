"""Minimal, pure-Python ext2 image writer for Scepter.

This replaces the Linux-only `mkfs.ext2` + loop-mount workflow: the whole
root filesystem is produced in memory and written into the disk image.

Layout produced (block size 4096, one block group):

    block 0          superblock at byte offset 1024 (rest of block unused)
    block 1          group descriptor table
    block 2          block bitmap
    block 3          inode bitmap
    block 4..        inode table (128-byte inodes)
    following blocks directory and file data (+ indirect blocks)

Only the features Scepter's ext2 driver needs are implemented: rev-1
filesystem, 128-byte inodes, EXT2_FEATURE_INCOMPAT_FILETYPE directory
entries, direct/single/double indirect block mapping.  No extents, no
journal, no checksums.
"""

from __future__ import annotations

import struct
import time

S_IFDIR = 0o040000
S_IFREG = 0o100000
S_IFLNK = 0o120000
FT_REG = 1
FT_DIR = 2
FT_SYMLINK = 7
EXT2_NDIR_BLOCKS = 12


class _Node:
    __slots__ = ("path", "ino", "is_dir", "mode", "data", "children", "parent")

    def __init__(self, path, ino, is_dir, parent, mode):
        self.path = path
        self.ino = ino
        self.is_dir = is_dir
        self.mode = mode
        self.data = b""
        self.children = []          # child paths, insertion ordered
        self.parent = parent


class Ext2Image:
    def __init__(self, total_bytes: int, block_size: int = 4096, inodes: int = 4096):
        if total_bytes % block_size:
            raise ValueError("filesystem size must be a multiple of the block size")
        self.block_size = block_size
        self.total_blocks = total_bytes // block_size
        self.inodes_count = inodes
        self.inode_size = 128
        self.first_ino = 11

        # Single block group: a 4 KiB block bitmap covers 32768 blocks.
        if self.total_blocks > block_size * 8:
            raise ValueError("filesystem too large for a single block group")

        self.blocks = bytearray(total_bytes)

        self.gdt_block = 1
        self.block_bitmap_block = 2
        self.inode_bitmap_block = 3
        self.inode_table_block = 4
        self.inode_table_blocks = (
            inodes * self.inode_size + block_size - 1
        ) // block_size
        self.next_block = self.inode_table_block + self.inode_table_blocks

        self.used_blocks = set(range(self.next_block))
        # Inodes 1..10 are reserved, root is inode 2.
        self.used_inodes = set(range(1, 11)) | {2}
        self.next_ino = self.first_ino

        self.nodes: dict[str, _Node] = {}
        self.root = _Node("/", 2, True, "/", S_IFDIR | 0o755)
        self.nodes["/"] = self.root
        self.children: dict[str, list[str]] = {"/": []}

        # Allocate metadata blocks by writing markers later; data blocks are
        # handed out on demand and never overlap the reserved region.
        # The bitmap itself is not materialised until finalize().

    # -- filesystem tree ---------------------------------------------------
    def _parent_of(self, path: str) -> str:
        return path.rsplit("/", 1)[0] or "/"

    def _basename(self, path: str) -> str:
        return path.rsplit("/", 1)[1]

    def mkdir(self, path: str, mode: int = 0o755) -> None:
        path = "/" + path.strip("/")
        if path == "/":
            return
        parent = self._parent_of(path)
        if parent not in self.nodes:
            self.mkdir(parent)
        if path in self.nodes:
            if not self.nodes[path].is_dir:
                raise ValueError(f"{path} exists and is not a directory")
            return
        ino = self._alloc_ino()
        node = _Node(path, ino, True, parent, S_IFDIR | mode)
        self.nodes[path] = node
        self.children[path] = []
        self.children[parent].append(path)

    def add_file(self, path: str, data: bytes, mode: int = 0o755) -> None:
        path = "/" + path.strip("/")
        parent = self._parent_of(path)
        if parent not in self.nodes:
            self.mkdir(parent)
        if path in self.nodes:
            raise ValueError(f"{path} already exists")
        ino = self._alloc_ino()
        node = _Node(path, ino, False, parent, S_IFREG | mode)
        node.data = bytes(data)
        self.nodes[path] = node
        self.children[parent].append(path)

    def add_symlink(self, path: str, target: str, mode: int = 0o777) -> None:
        """Add a slow (block-backed) symlink; target is stored as file data."""
        path = "/" + path.strip("/")
        parent = self._parent_of(path)
        if parent not in self.nodes:
            self.mkdir(parent)
        if path in self.nodes:
            raise ValueError(f"{path} already exists")
        ino = self._alloc_ino()
        node = _Node(path, ino, False, parent, S_IFLNK | mode)
        node.data = target.encode()
        self.nodes[path] = node
        self.children[parent].append(path)

    # -- low-level helpers -------------------------------------------------
    def _alloc_ino(self) -> int:
        ino = self.next_ino
        if ino > self.inodes_count:
            raise RuntimeError("out of inodes")
        self.next_ino += 1
        self.used_inodes.add(ino)
        return ino

    def _alloc_block(self) -> int:
        b = self.next_block
        if b >= self.total_blocks:
            raise RuntimeError("out of data blocks")
        self.next_block += 1
        self.used_blocks.add(b)
        return b

    def _write_block(self, block: int, data: bytes) -> None:
        off = block * self.block_size
        end = off + len(data)
        self.blocks[off:end] = data
        if end > (block + 1) * self.block_size:
            raise ValueError("write crosses a block boundary")

    def _store_blocks(self, blocks: list[int]) -> tuple[list[int], int]:
        """Build i_block[] for a list of data blocks; return (i_block, indirect_count)."""
        ib = [0] * 15
        n = len(blocks)
        for i in range(min(n, EXT2_NDIR_BLOCKS)):
            ib[i] = blocks[i]
        indirect = 0

        rest = blocks[EXT2_NDIR_BLOCKS:]
        if rest:
            indirect += 1
            ind_block = self._alloc_block()
            ib[12] = ind_block
            ptrs = rest[:1024]
            ptrs = ptrs + [0] * (1024 - len(ptrs))
            self._write_block(ind_block, struct.pack("<1024I", *ptrs))
            rest = rest[1024:]

        if rest:
            indirect += 1
            dind_block = self._alloc_block()
            ib[13] = dind_block
            l1 = []
            while rest:
                chunk, rest = rest[:1024], rest[1024:]
                indirect += 1
                ind2 = self._alloc_block()
                l1.append(ind2)
                chunk = chunk + [0] * (1024 - len(chunk))
                self._write_block(ind2, struct.pack("<1024I", *chunk))
            l1 = l1 + [0] * (1024 - len(l1))
            self._write_block(dind_block, struct.pack("<1024I", *l1))

        if rest:
            raise ValueError("file too large for the ext2 builder")
        return ib, indirect

    def _dirent(self, ino: int, name: str, ftype: int) -> bytes:
        raw = name.encode("ascii")
        rec_len = (8 + len(raw) + 3) & ~3
        head = struct.pack("<IHBB", ino, rec_len, len(raw), ftype)
        return head + raw + b"\0" * (rec_len - 8 - len(raw))

    def _build_dir_blocks(self, node: _Node) -> list[int]:
        entries = [self._dirent(node.ino, ".", FT_DIR),
                   self._dirent(self.nodes[node.parent].ino, "..", FT_DIR)]
        for child_path in self.children[node.path]:
            child = self.nodes[child_path]
            entries.append(
                self._dirent(
                    child.ino,
                    self._basename(child_path),
                    FT_DIR if child.is_dir else
                    (FT_SYMLINK if (child.mode & 0o170000) == S_IFLNK else FT_REG),
                )
            )

        # Pack entries into one or more blocks; the last entry of each block
        # absorbs the remaining space (rec_len need not be minimal).
        blocks: list[bytes] = []
        cur = bytearray()
        starts: list[int] = []
        for ent in entries:
            if len(cur) + len(ent) > self.block_size:
                last = starts[-1]
                struct.pack_into("<H", cur, last + 4, self.block_size - last)
                blocks.append(bytes(cur) + b"\0" * (self.block_size - len(cur)))
                cur = bytearray()
                starts = []
            starts.append(len(cur))
            cur += ent
        if cur:
            last = starts[-1]
            struct.pack_into("<H", cur, last + 4, self.block_size - last)
            blocks.append(bytes(cur) + b"\0" * (self.block_size - len(cur)))

        out = []
        for blk in blocks:
            b = self._alloc_block()
            self._write_block(b, blk)
            out.append(b)
        return out

    # -- finalize ----------------------------------------------------------
    def finalize(self) -> bytes:
        # 1. Allocate file data blocks and remember their i_block mappings.
        inode_layout: dict[str, tuple[list[int], int, int]] = {}
        for path, node in self.nodes.items():
            if node.is_dir:
                continue
            # Short symlinks: fast symlink (target stored in i_block[], Linux
            # compatible, i_blocks == 0).  Longer targets use block storage.
            if ((node.mode & 0o170000) == S_IFLNK and
                    len(node.data) <= 60):
                raw = node.data + b"\0" * (60 - len(node.data))
                ib = list(struct.unpack("<15I", raw))
                inode_layout[path] = (ib, len(node.data), 0)
                continue
            nblocks = (len(node.data) + self.block_size - 1) // self.block_size
            data_blocks = [self._alloc_block() for _ in range(nblocks)]
            for i, b in enumerate(data_blocks):
                chunk = node.data[i * self.block_size:(i + 1) * self.block_size]
                self._write_block(b, chunk)
            ib, indirect = self._store_blocks(data_blocks)
            used512 = (nblocks + indirect) * (self.block_size // 512)
            inode_layout[path] = (ib, len(node.data), used512)

        # 2. Directories.
        for path, node in self.nodes.items():
            if not node.is_dir:
                continue
            dblocks = self._build_dir_blocks(node)
            ib, indirect = self._store_blocks(dblocks)
            used512 = (len(dblocks) + indirect) * (self.block_size // 512)
            inode_layout[path] = (ib, self.block_size * len(dblocks), used512)

        # 3. Inode records.
        now = int(time.time()) & 0xFFFFFFFF
        for path, node in self.nodes.items():
            ib, size, used512 = inode_layout[path]
            if node.is_dir:
                links = 2 + sum(
                    1 for c in self.children[path] if self.nodes[c].is_dir
                )
            else:
                links = 1
            rec = bytearray(self.inode_size)
            struct.pack_into("<HHI", rec, 0, node.mode, 0, size)
            struct.pack_into("<III", rec, 8, now, now, now)
            struct.pack_into("<HH", rec, 24, 0, links)
            struct.pack_into("<III", rec, 28, used512, 0, 0)
            struct.pack_into("<15I", rec, 40, *ib)
            struct.pack_into("<I", rec, 100, 0)      # i_generation
            struct.pack_into("<I", rec, 104, 0)      # i_file_acl
            struct.pack_into("<I", rec, 108, 0)      # i_dir_acl
            struct.pack_into("<I", rec, 112, 0)      # i_faddr
            off = (self.inode_table_block * self.block_size
                   + (node.ino - 1) * self.inode_size)
            self.blocks[off:off + self.inode_size] = rec

        # 4. Bitmaps.
        block_bitmap = bytearray(self.block_size)
        for b in self.used_blocks:
            block_bitmap[b // 8] |= 1 << (b % 8)
        self._write_block(self.block_bitmap_block, block_bitmap)

        inode_bitmap = bytearray(self.block_size)
        for ino in self.used_inodes:
            inode_bitmap[(ino - 1) // 8] |= 1 << ((ino - 1) % 8)
        self._write_block(self.inode_bitmap_block, inode_bitmap)

        free_blocks = self.total_blocks - len(self.used_blocks)
        free_inodes = self.inodes_count - len(self.used_inodes)
        dir_count = sum(1 for n in self.nodes.values() if n.is_dir)

        # 5. Group descriptor table.
        gdt = struct.pack(
            "<IIIHHHH12s",
            self.block_bitmap_block,
            self.inode_bitmap_block,
            self.inode_table_block,
            free_blocks & 0xFFFF,
            free_inodes & 0xFFFF,
            dir_count & 0xFFFF,
            0,
            b"\0" * 12,
        )
        self._write_block(self.gdt_block, gdt)

        # 6. Superblock at byte offset 1024.
        sb = bytearray(1024)
        struct.pack_into("<I", sb, 0, self.inodes_count)
        struct.pack_into("<I", sb, 4, self.total_blocks)
        struct.pack_into("<I", sb, 8, 0)                 # reserved blocks
        struct.pack_into("<I", sb, 12, free_blocks)
        struct.pack_into("<I", sb, 16, free_inodes)
        struct.pack_into("<I", sb, 20, 0)                # first data block (4K)
        struct.pack_into("<I", sb, 24, 2)                # log2(4096/1024)
        struct.pack_into("<I", sb, 28, 2)                # frag size
        struct.pack_into("<I", sb, 32, self.total_blocks)
        struct.pack_into("<I", sb, 36, self.total_blocks)
        struct.pack_into("<I", sb, 40, self.inodes_count)
        struct.pack_into("<I", sb, 44, now)              # mtime
        struct.pack_into("<I", sb, 48, now)              # wtime
        struct.pack_into("<H", sb, 52, 0)                # mount count
        struct.pack_into("<H", sb, 54, 0xFFFF)           # max mount count
        struct.pack_into("<H", sb, 56, 0xEF53)           # magic
        struct.pack_into("<H", sb, 58, 1)                # EXT2_VALID_FS
        struct.pack_into("<H", sb, 60, 1)                # errors: continue
        struct.pack_into("<H", sb, 62, 0)                # minor revision
        struct.pack_into("<I", sb, 64, now)              # last check
        struct.pack_into("<I", sb, 68, 0)                # check interval
        struct.pack_into("<I", sb, 72, 0)                # creator OS: Linux
        struct.pack_into("<I", sb, 76, 1)                # DYNAMIC_REV
        struct.pack_into("<H", sb, 80, 0)                # def_resuid
        struct.pack_into("<H", sb, 82, 0)                # def_resgid
        struct.pack_into("<I", sb, 84, self.first_ino)
        struct.pack_into("<H", sb, 88, self.inode_size)
        struct.pack_into("<H", sb, 90, 0)                # block group nr
        struct.pack_into("<I", sb, 92, 0)                # compat
        struct.pack_into("<I", sb, 96, 0x0002)           # incompat: FILETYPE
        struct.pack_into("<I", sb, 100, 0)               # ro_compat
        sb[104:120] = bytes(range(16))                   # uuid (fixed)
        sb[120:136] = b"ScepterRoot".ljust(16, b"\0")
        sb[136:200] = b"/".ljust(64, b"\0")
        self.blocks[1024:2048] = sb

        return bytes(self.blocks)
