"""Small pure-Python FAT16 image writer used for the Scepter boot partition.

The boot partition only needs to carry /boot/kernel.elf (the boot loader
reads it through the BIOS and this filesystem).  The writer understands the
8.3 names used by the boot loader and produces a normal FAT16 filesystem
with two copies of the FAT, so it can also be inspected with host tools.
"""

from __future__ import annotations

import struct

ATTR_DIR = 0x10
ATTR_ARCHIVE = 0x20
ATTR_VOLUME = 0x08
ATTR_LFN = 0x0F


def _name83(name: str) -> bytes:
    """Convert 'kernel.elf' to the 11-byte uppercase 8.3 form."""
    if name in (".", ".."):
        return name.ljust(11).encode("ascii")
    name = name.upper()
    if "." in name:
        base, ext = name.rsplit(".", 1)
    else:
        base, ext = name, ""
    if not base or len(base) > 8 or len(ext) > 3:
        raise ValueError(f"name does not fit FAT 8.3: {name!r}")
    return base.ljust(8).encode("ascii") + ext.ljust(3).encode("ascii")


class _Node:
    __slots__ = ("name", "is_dir", "data", "children", "parent",
                 "first_cluster", "clusters", "size")

    def __init__(self, name, is_dir, parent=None):
        self.name = name
        self.is_dir = is_dir
        self.data = b""
        self.children = []
        self.parent = parent
        self.first_cluster = 0
        self.clusters = []
        self.size = 0


class Fat16Image:
    def __init__(self, total_sectors: int = 20480, root_entries: int = 128,
                 sectors_per_cluster: int = 1, reserved_sectors: int = 1,
                 num_fats: int = 2):
        self.total_sectors = total_sectors
        self.root_entries = root_entries
        self.spc = sectors_per_cluster
        self.reserved = reserved_sectors
        self.num_fats = num_fats
        self.sector_size = 512
        self.root = _Node("", True)

        # FAT16 geometry (iterate because FAT size depends on cluster count).
        self.root_dir_sectors = (root_entries * 32 + 511) // 512
        sf = 1
        while True:
            data_sectors = (total_sectors - reserved_sectors
                            - num_fats * sf - self.root_dir_sectors)
            clusters = data_sectors // sectors_per_cluster
            need = ((clusters + 2) * 2 + 511) // 512
            if need == sf:
                break
            sf = need
        self.sectors_per_fat = sf
        self.data_sectors = data_sectors
        self.cluster_count = clusters
        if not (4085 <= clusters < 65525):
            raise ValueError(f"not a FAT16 cluster count: {clusters}")
        self.cluster_bytes = sectors_per_cluster * 512
        self.fat = [0] * (clusters + 2)
        self.fat[0] = 0xFFF8
        self.fat[1] = 0xFFFF
        self.next_cluster = 2

    # -- tree --------------------------------------------------------------
    def _split(self, path: str):
        parts = [p for p in path.strip("/").split("/") if p]
        return parts

    def add_file(self, path: str, data: bytes) -> None:
        parts = self._split(path)
        if not parts:
            raise ValueError("empty path")
        node = self.root
        for part in parts[:-1]:
            child = next((c for c in node.children
                          if c.is_dir and c.name.upper() == part.upper()), None)
            if child is None:
                child = _Node(part, True, node)
                node.children.append(child)
            node = child
        leaf = _Node(parts[-1], False, node)
        leaf.data = bytes(data)
        leaf.size = len(leaf.data)
        node.children.append(leaf)

    # -- allocation --------------------------------------------------------
    def _alloc_cluster(self) -> int:
        c = self.next_cluster
        if c > self.cluster_count + 1:
            raise RuntimeError("FAT16 image is full")
        self.next_cluster += 1
        return c

    def _alloc_chain(self, count: int) -> list[int]:
        chain = [self._alloc_cluster() for _ in range(count)]
        for a, b in zip(chain, chain[1:]):
            self.fat[a] = b
        if chain:
            self.fat[chain[-1]] = 0xFFFF
        return chain

    def _walk(self, node: _Node):
        yield node
        for c in node.children:
            yield from self._walk(c)

    def build(self) -> bytes:
        # 1. Allocate file chains.
        for node in self._walk(self.root):
            if node.is_dir:
                continue
            if node.size == 0:
                continue
            n = (node.size + self.cluster_bytes - 1) // self.cluster_bytes
            node.clusters = self._alloc_chain(n)
            node.first_cluster = node.clusters[0]

        # 2. Allocate directory clusters (root lives in the fixed root area).
        dirs = [n for n in self._walk(self.root) if n.is_dir and n is not self.root]
        for node in dirs:
            entries = 2 + len(node.children)
            n = (entries * 32 + self.cluster_bytes - 1) // self.cluster_bytes
            node.clusters = self._alloc_chain(n)
            node.first_cluster = node.clusters[0]

        # 3. Directory contents.
        def dir_entry(node: _Node, name83: bytes, attr: int, cluster: int,
                      size: int) -> bytes:
            return struct.pack(
                "<11sBBBHHHHHHHI",
                name83, attr, 0, 0,
                0, 0, 0,             # create time/date, access date
                (cluster >> 16) & 0xFFFF,
                0, 0,                # write time/date
                cluster & 0xFFFF,
                size & 0xFFFFFFFF,
            )

        def dot_entry(name: str, cluster: int) -> bytes:
            return dir_entry(_Node("", True), _name83(name), ATTR_DIR,
                             cluster, 0)

        def dir_bytes(node: _Node) -> bytes:
            out = bytearray()
            if node is not self.root:
                out += dot_entry(".", node.first_cluster)
                out += dot_entry("..", 0 if node.parent is self.root
                                 else node.parent.first_cluster)
            for child in node.children:
                attr = ATTR_DIR if child.is_dir else ATTR_ARCHIVE
                out += dir_entry(child, _name83(child.name), attr,
                                 child.first_cluster,
                                 0 if child.is_dir else child.size)
            return bytes(out)

        # fixed root directory area
        root_data = dir_bytes(self.root)
        root_area = bytearray(self.root_dir_sectors * 512)
        if len(root_data) > len(root_area):
            raise RuntimeError("FAT16 root directory overflow")
        root_area[:len(root_data)] = root_data

        # image skeleton
        img = bytearray(self.total_sectors * 512)

        fat_area = bytearray(self.sectors_per_fat * 512)
        struct.pack_into(f"<{len(self.fat)}H", fat_area, 0, *self.fat)

        # 4. Write boot sector (BPB).
        vbr = bytearray(512)
        vbr[0:3] = b"\xEB\x3C\x90"
        vbr[3:11] = b"SCEPTER "
        struct.pack_into("<H", vbr, 11, 512)
        vbr[13] = self.spc
        struct.pack_into("<H", vbr, 14, self.reserved)
        vbr[16] = self.num_fats
        struct.pack_into("<H", vbr, 17, self.root_entries)
        struct.pack_into("<H", vbr, 19,
                         self.total_sectors if self.total_sectors < 65536 else 0)
        vbr[21] = 0xF8
        struct.pack_into("<H", vbr, 22, self.sectors_per_fat)
        struct.pack_into("<H", vbr, 24, 63)     # sectors per track
        struct.pack_into("<H", vbr, 26, 16)     # heads
        struct.pack_into("<I", vbr, 28, 0)      # hidden sectors (partition-relative)
        struct.pack_into("<I", vbr, 32,
                         self.total_sectors if self.total_sectors >= 65536 else 0)
        vbr[36] = 0x80
        vbr[37] = 0
        vbr[38] = 0x29
        struct.pack_into("<I", vbr, 39, 0x5C455054)
        vbr[43:54] = b"SCEPTERBOOT"
        vbr[54:62] = b"FAT16   "
        vbr[510:512] = b"\x55\xAA"
        img[0:512] = vbr

        for i in range(self.num_fats):
            off = (self.reserved + i * self.sectors_per_fat) * 512
            img[off:off + len(fat_area)] = fat_area

        root_off = (self.reserved + self.num_fats * self.sectors_per_fat) * 512
        img[root_off:root_off + len(root_area)] = root_area

        data_off = (self.reserved + self.num_fats * self.sectors_per_fat
                    + self.root_dir_sectors) * 512

        def cluster_off(c: int) -> int:
            return data_off + (c - 2) * self.cluster_bytes

        # 5. Write directory contents into their clusters.
        for node in dirs:
            data = dir_bytes(node)
            data = data + b"\0" * (len(node.clusters) * self.cluster_bytes
                                   - len(data))
            off = cluster_off(node.first_cluster)
            img[off:off + len(data)] = data

        # 6. Write files.
        for node in self._walk(self.root):
            if node.is_dir or node.size == 0:
                continue
            data = node.data + b"\0" * (len(node.clusters) * self.cluster_bytes
                                        - node.size)
            off = cluster_off(node.first_cluster)
            img[off:off + len(data)] = data

        return bytes(img)
