# Storage stack


Storage devices, block numbering, IDE/AHCI/floppy drivers, partition tables
(MBR/EBR and GPT), root filesystem discovery and the registered filesystems.
This is the detailed storage chapter referenced from [drivers.md](drivers.md).

### 1.1 Device numbering and registration

`block_init()` runs IDE first, then AHCI, then floppy, then the MBR scanner.
Block IDs are:

| ID | Device | Notes |
| ---: | --- | --- |
| 0-3 | `/dev/hda`..`/dev/hdd` | IDE/ATA raw disks |
| 4-7 | `/dev/hda1`..`/dev/hddN` | One IDE partition block device per disk; `scnd_id` selects primary 1-4 and logical 5-255 |
| 8-11 | `/dev/sda`..`/dev/sdd` | AHCI raw disks; not the default test/boot disk |
| 12-15 | `/dev/sda1`..`/dev/sddN` | One AHCI partition block device per disk; `scnd_id` selects primary 1-4 and logical 5-255 |
| 16 | `/dev/cd0` | ATAPI CD-ROM; 2048-byte logical sectors |
| 17 | `/dev/fd0` | Floppy drive A (format detected per media) |
| 18 | `/dev/fd1` | Floppy drive B (format detected per media) |

The default boot/test image is attached through IDE. AHCI is compiled and
initialized when a SATA controller is present, but remains unchanged and is
not the default disk. Partition devices are registered only for valid MBR
entries.

### 1.2 IDE/ATA

`driver/block/ide.c` scans PCI for IDE controllers (class 01, subclass 01),
uses native BARs when advertised, falls back to legacy ports 0x1F0/0x170 when
no PCI IDE controller is found, and identifies master/slave devices with
IDENTIFY. Drives support:

- LBA48 when IDENTIFY advertises it, otherwise LBA28.
- Bus-master DMA via a 32 KiB physically contiguous buffer and one PRDT
  entry; PIO fallback if DMA is unavailable or fails.
- ATAPI packet commands for CD-ROMs; READ(10) data transfers use bus-master
  DMA with a PIO fallback. READ CAPACITY is handled to obtain the 2048-byte
  sector count.

### 1.3 AHCI

`driver/block/ahci.c` is present and its scope is unchanged: PCI SATA
discovery, per-port command lists/FIS areas, 128 KiB DMA bounce buffers,
IDENTIFY and LBA48/LBA28 DMA read/write. AHCI is disabled at init when the CPU
has no TSC (486-class systems use IDE); otherwise its boot-time waits use the
TSC calibrated against the PIT. Runtime completion uses the port interrupt and
`poll` fallback when the IRQ is unusable. It is not part of the default
boot/test disk path and has no NCQ/MSI-X support.

### 1.4 Floppy

`driver/block/floppy.c` drives the FDC for drives A/B using DMA channel 2 and a
512-byte bounce slot below 16 MiB, polling the FDC rather than requiring IRQ6.
It registers `/dev/fd0` and `/dev/fd1` even when a drive has no media.

Supported MFM formats (512-byte sectors):

| Format | Cylinders / heads / sectors per track | Sectors | Data rate |
| --- | --- | ---: | --- |
| 3.5" 1.44 MB | 80 / 2 / 18 | 2880 | 500 kbps |
| 3.5" 720 KB | 80 / 2 / 9 | 1440 | 250 kbps |
| 3.5" 2.88 MB | 80 / 2 / 36 | 5760 | 1 Mbps |
| 5.25" 1.2 MB | 80 / 2 / 15 | 2400 | 500 kbps |
| 5.25" 360 KB | 40 / 2 / 9 | 720 | 300 kbps |
| 5.25" 320 KB | 40 / 2 / 8 | 640 | 250 kbps |
| 5.25" 180 KB | 40 / 1 / 9 | 360 | 300 kbps |
| 5.25" 160 KB | 40 / 1 / 8 | 320 | 300 kbps |

**Media type detection.** Media presence and format are probed lazily per
drive (`floppy_probe_format`): the FDC data rate is programmed via the Data
Rate Select register (DSR, write 0x3F4: 0=500k, 1=300k, 2=250k, 3=1M), the FDC
is recalibrated and READ ID checked, then each candidate format is tried at
its data rate by reading track 0 sector 1; the candidate is confirmed by its
last sector (sectors/track), the side-1 and cylinder-41 boundaries so 1.44 MB
is not confused with 1.2 MB and 720 KB is not confused with 360 KB.  (Note
QEMU uses 250 kbps for 3.5" 720K and 5.25" 320K, 300 kbps for 5.25" 360K.)
The detected geometry (cylinders, heads, sectors/track, rate) drives all
LBA-to-CHS translation.  A failed transfer invalidates the cached media so the
next access re-detects it; stale FDC interrupt results after failed probes are
drained during recalibration.

### 1.5 Partitions and MBR/EBR

`driver/block/part_mbr.c` parses primary MBR entries and follows EBR chains
for extended partitions (`0x05`, `0x0F`, `0x85`). Partition metadata is a
dynamic linked list per disk; primary partitions keep numbers 1-4 and logical
partitions are numbered from 5 upward. One partition block device is
registered per disk and `scnd_id` selects any primary or logical partition on
that disk. Devfs exposes `/dev/hda1`..`/dev/hdaN` with multi-digit support
(e.g. `hdb10`). The extended container itself is exposed as its primary
number, while its logical partitions are exposed as 5, 6, ...

**EBR loopback safety.** Logical-partition scanning treats the extended
container as a bounded region: every EBR and logical extent must lie inside
the extended container and the disk (IDE/AHCI register their sector counts).
Chain links must point strictly forward (`next > current`) and not to an
already visited EBR LBA; a self-loop, back-link, out-of-bounds link or more
than 128 EBRs terminates the chain. Logical entries with zero/overflowing
extents, overlapping an EBR sector or an earlier logical partition are
ignored. Partitions discovered before an invalid link are kept.

### 1.6 GPT

`driver/block/part_gpt.c`/`part_gpt.h` implement GUID Partition Tables. A
protective MBR entry (type `0xEE`) directs the scanner to `gpt_parse()`:

- Primary GPT header at LBA 1, signature `EFI PART`, revision 1.0, header
  CRC32 verified over `header_size` bytes with the CRC field zeroed, current
  LBA = 1, backup LBA inside the disk, `first_usable_lba <= last_usable_lba`.
- Partition entry array at `entries_lba` with `entry_count` /
  `entry_size` validated (64..4096 bytes, count <= 1024, array inside disk)
  and its CRC32 verified.
- Each non-empty entry (non-zero type GUID) is validated against the usable
  LBA range; partitions are numbered 1..N by glyph entry index and exposed as
  `/dev/hda1`, `/dev/hda2`, ... through the same per-disk partition block
  device and devfs nodes as MBR partitions.
- Known type GUIDs map to legacy type codes (Linux filesystem `0x83`, Linux
  swap `0x82`, EFI System `0xEF`, Microsoft basic data `0x07`, etc.); unknown
  GUIDs default to `0x83`. Legacy BIOS bootable (attribute bit 2) is honoured.

If a `0xEE` disk has an invalid GPT header or entry CRC, the driver reports it
and falls back to reading plain MBR entries.

### 1.7 Media update

`block_media_update()` (also exported as the `BLOCK_IOCTL_MEDIA_UPDATE` ioctl
on any block device) flushes and drops the block cache, calls
`floppy_reprobe_all()` to forget cached media/format state and re-detect both
drives, then `mbr_reprobe()` re-reads every registered disk's partition table
(MBR/EBR or GPT), unregisters devfs nodes of removed partitions and registers
the new ones. `BLOCK_IOCTL_GET_SECTORS` and `BLOCK_IOCTL_GET_MEDIA` query the
floppy media geometry/presence. Useful after inserting/changing a floppy or an
externally updated disk image.

### 1.5 Partitions and MBR

`driver/block/part_mbr.c` parses primary MBR entries and follows EBR chains
for extended partitions (`0x05`, `0x0F`, `0x85`). Partition metadata is a
dynamic linked list per disk; primary partitions keep numbers 1-4 and logical
partitions are numbered from 5 upward. One partition block device is
registered per disk and `scnd_id` selects any primary or logical partition on
that disk. Devfs exposes `/dev/hda1`..`/dev/hdaN` with multi-digit support
(e.g. `hdb10`). The extended container itself is exposed as its primary
number, while its logical partitions are exposed as 5, 6, ...; GPT, other
partition schemes and EBR chains outside the 128-link safety limit are not
supported. A QEMU test disk with a primary partition, an extended container
and logical partitions 5-7 was detected as `hdb1/hdb2/hdb5/hdb6/hdb7`;
`mount /dev/hdb5 /mnt` read and wrote the ext2 filesystem successfully.

### 1.8 Root filesystem discovery

`kernel/kernel.c` parses `root=` and `console=` from the boot command line.
Root selection is:

1. `root=UUID=...` or `root=LABEL=...`: probe every primary/logical
   partition device first, then non-partition devices with `scnd_id=0`, then
   raw IDE/AHCI disks in a second pass. This avoids treating a partitioned
   disk as a whole filesystem.
2. `root=/dev/...`: resolve the device name (including multi-digit logical
   names such as `/dev/hda5`) through devfs and try that device/partition.
3. Any failure falls back to the BCB `root_partition` (default 2, range
   1-255) on the first registered partition device that probes successfully.

Probe callbacks run in filesystem registration order: minix3, ext2, FAT,
ISO9660, bootvol. A successful probe returns a label/UUID where the driver
supports one, and the first matching filesystem is mounted at `/`. Userland
`mount` and the mount syscall pass `auto`/empty type to the same probe path,
so `mount /dev/hda1 /mnt` mounts the bootfs volume as `bootvol`.

Mount paths follow the calling process's chroot/cwd view: `mount` stores the
resolved global path (e.g. after `chroot("/mnt")`, mounting `"/boot"` registers
`"/mnt/boot"`), and `fs_is_mounted`/`fs_unmount` resolve their argument the same
way.  `fs_unmount` refuses (`-1`/`EINVAL`) to unmount the chroot root itself or
any mount that contains it (the disk root at `/mnt`, or `/`), so the live root
cannot be torn down by `umount /` or `umount /mnt`.  `/proc/mounts` lists only
mounts at or below the caller's chroot root, rebased to that view (after
`chroot("/mnt")` it shows `/`, `/dev`, `/proc`, `/tmp`, ... rather than the
initramfs's global `/mnt/...` paths).

### 1.9 Filesystems

| Driver | Access | Notes |
| --- | --- | --- |
| ext2 | read/write | Root filesystem; hard links, symlinks, chmod/chown/utime, truncate |
| minix3 | read/write | Hard links, symlinks, metadata operations |
| FAT12/16/32 | read/write | 8.3 + VFAT LFN, create/delete/rename, FSInfo, DOS timestamps, read-only attribute, chmod/utime; no exFAT |
| ISO9660 | read-only | Basic PVD, multi-block directories; no Joliet/Rock Ridge/multi-extent |
| bootvol (`bootfs`) | in-place write only | Fixed files `bcb`, `kernel.img`, `initrd.img`; `initrd.img` is read/write in place; creation/deletion/mkdir/size changes denied |
| devfs | pseudo | Device nodes |
| procfs | pseudo | `/proc/version`, `uptime`, `meminfo`, `cpuinfo`, `loadavg`, `stat`, `tasks`, `mounts` |
| tmpfs | pseudo/read-write | In-memory files under `/tmp` |

The boot volume is a separate `bootfs` (MBR type `0xDA`) partition with a
superblock and fixed `bcb`, `kernel.img` and `initrd.img` extents. The
kernel's `bootvol` driver mounts it (probeable, no label/UUID) and permits
in-place writes for self-update; `initrd.img` is a normal bootfs file that
can be opened, read and overwritten in place (its 4 MiB capacity is fixed
and its content is the gzip-cpio initramfs image; the BCB's initramfs
offset/size/CRC select the active image in that extent).
