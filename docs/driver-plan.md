# Scepter driver and filesystem UAPI parity plan

**Status:** planning document (2027-01-02). This is a gap audit and execution
plan, not a claim of current support. The implementation inventory remains
[drivers.md](drivers.md), [storage.md](storage.md), [video.md](video.md),
[net.md](net.md) and [acpi.md](acpi.md); the companion plans are
[procfs-plan.md](procfs-plan.md) and [sysfs-plan.md](sysfs-plan.md).

## 1. Scope and definition of done

Scepter does not aim to implement every Linux driver.  It does aim to make
**every driver it ships UAPI-compatible with Linux**: a Linux i386 userspace
program that opens the documented node must see the same node name, major/minor
number, file operations, ioctl numbers and structures, poll/read/write
semantics, error codes, permissions, sysfs/procfs attributes and uevent
contract as it would on Linux.  Private "almost Linux" ioctls or Scepter major
numbers do not count as parity.

The reference surface is the vendored Linux 2.6.32 i386 UAPI
(`third_party/linux-uapi`, see Appendix C of [linux-cap.md](linux-cap.md)),
plus the ioctl/sysfs ABI of the same Linux devices that later udev, BusyBox,
e2fsprogs, util-linux, input-utils and hwmon tools rely on.  Where a newer
Linux facility is deliberately adopted, it is listed explicitly in section 7.

Deliberate non-goals:

- x86-64, x32, PAE-only or SMP device paths; single-CPU i386 remains the target.
- DRM/KMS, sound/ALSA, wireless, Bluetooth, SCSI HBA drivers beyond the ATA/USB
  storage paths needed for parity, GPU acceleration, VFIO, USB 3.0/xHCI.
- All Linux class drivers.  For the new USB controllers the supported class
  set is **hub + HID + mass storage** (plus usbfs passthrough); other classes
  are left unbound and visible only to usbfs.
- A Linux-identical **implementation**; parity is at the UAPI boundary and in
  on-disk formats, not internal data structures.

"Done" for a driver means all of the following are true:

1. Node name, dev_t/major/minor, modes and ownership follow Linux (section 2).
2. Every ioctl in its Linux 2.6.32 UAPI class is implemented or deliberately
   returns the same documented error as Linux for an unsupported operation;
   no private ioctl constants remain on the public path.
3. read/write/poll/mmap/open/close/fsync/blocking/nonblocking and llseek
   behavior match Linux for that device class, including `-EFAULT`, `-EINVAL`,
   `-ENOTTY`, `-EAGAIN`, `-EACCES`, `-EBUSY` and partial-copy semantics.
4. Required `/sys` attributes and symlinks and `/proc` entries exist with
   Linux names, formats, permissions and update rules; uevents are emitted for
   device add/remove/change.
5. Removal, re-probe, media change and error recovery do not leave stale
   devices, UAFs or leaked interrupts/BARs/DMA memory.
6. A focused QEMU test exercises both the normal path and at least one
   negative path for the driver, and third-party Linux tools from the image
   (for example `lsusb`, `lspci`, `ethtool`, `hwclock`, `e2fsck`, `input`
   test programs) work unchanged.

## 2. Cross-cutting gaps found by the audit

These gaps affect several drivers and must be fixed before driver-specific
UAPI can be claimed complete.

### 2.1 Device numbers and `/dev` nodes are Scepter-private

Current devfs stores `prim_id` as if it were a Linux major and `scnd_id` as a
minor.  Linux ABI consumers use fixed major/minor pairs and `/dev` names; for
example current `/dev/null` is registered as char `5:0`, while Linux is
`1:3`; `/dev/tty0` is `2:0xf0`, while Linux is `4:0`; `/dev/fb0` is `14:0`,
while Linux is `29:0`; `/dev/sda` uses block `8`, while Linux uses major 8
with a different minor layout.  `/dev/cd0` is not `/dev/sr0`.

Audit of current registrations:

| Current node(s) | Current ID | Linux dev_t / name target |
| --- | --- | --- |
| `/dev/hda`..`/dev/hdd` (+ partitions) | block prim 0-3, scnd=partition | `/dev/hd[a-d]` major 3, disks minor 0/64/128/192, partition minor disk+N |
| `/dev/sda`..`/dev/sdd` (+ partitions) | block prim 8-11 | `/dev/sd[a-z]` major 8, disk minor N*16, partition N*16+P - 1 |
| `/dev/cd0` | block prim 16, 2048-byte sectors | `/dev/sr0` major 11:0 (SG_IO/CDROM ioctls) |
| `/dev/fd0`, `/dev/fd1` | block prim 17-18 | major 2:0, 2:1 |
| `/dev/tty0`..`tty12` | char 2, minors 0xf0/0..11 | `/dev/tty0`..`/dev/tty63` major 4:0..63; `/dev/console` 5:1; `/dev/tty` 5:0 |
| `/dev/ttyS0`..`ttyS3` | char 17..20 | major 4, minors 64..67 |
| `/dev/serial0`..`serial3` | char 10..13 | Linux does not expose these names; remove or keep as non-UAPI aliases to ttyS* |
| `/dev/ptmx` | absent | major 5:2 with `/dev/pts/N` devpts nodes |
| `/dev/fb0` | char 14:0 | major 29:0 (29-31 range) |
| `/dev/rtc0` | char 4:0 | major 254:0; `/dev/rtc` compatibility node 10:135 or symlink |
| `/dev/null`, `/dev/zero` | char 5:0, 6:0 | `/dev/null` 1:3, `/dev/zero` 1:5 |
| `/dev/full` | absent | 1:7 |
| `/dev/random`, `/dev/urandom` | char 7:0, 8:0 | 1:8, 1:9 |
| `/dev/kmsg` | char 16:0 | 1:11 |
| `/dev/input0` | char 18:0 | Linux has no such node; `/dev/input/eventN` 13:64+N |
| `/dev/kbd0` | char 3:0 | no Linux UAPI node; evdev keyboard only |
| `/dev/mouse` | char 15:0 | `/dev/input/mouseN` 13:32+N; `/dev/input/mice` 13:63 |
| `/dev/vga0` | char 0:0 | no Linux UAPI node; VGA console is tty/vcsa, framebuffer is fb0 |
| `/dev/pit0` | char 1:0 | no Linux UAPI node; clocksource/clockevents via sysfs/procfs |
| `/dev/pcspk` | char 9:0 | no Linux char node; console `KDMKTONE`/`KIOCSOUND` + input EV_SND |
| `/dev/apm_bios` | char 20:0 | major 10:134 (misc), `/proc/apm`, sysfs misc |
| `/dev/sg*`, `/dev/bus/usb/*`, `/dev/pts/*` | absent | required by SCSI generic, usbfs and devpts plans |

There is also an ID collision to fix in the audit: `serial_tty.c` uses char IDs
17..20 for `ttyS0..ttyS3`, while `acpi.c` registers `apm_bios` with char ID 20.
A single char-device registry keyed by `prim_id` therefore collides when four
serial ports and APM are both present.  The new dev_t registry must make such
collisions impossible.

**Plan:** introduce a `dev_t` (major, minor) allocator and a Linux-compatible
device model (section 2.2).  Convert devfs to a devtmpfs-like dynamic `/dev`
implementation that creates nodes from `device_add()` and uevents, copies the
Linux major/minor tables for implemented classes, and keeps old private node
creation out of the UAPI path.  For block devices, use Linux minor layouts:
IDE `hd` major 3 with disk stride 64; SCSI/SATA/USB `sd` major 8 with disk
stride 16; `sr` major 11; `sg` major 21; floppy major 2.  For character
devices use the standard mem (1), tty (4), console/ptmx (5), misc (10), input
(13), fb (29), and RTC (254) majors.  The devtmpfs node name, mode and owner
must be settable by the driver and reflected in `/sys/dev/{char,block}/M:m`
and `dev` attributes.

### 2.2 No shared device model, no sysfs, no uevents

Drivers currently call `devfs_register_device()` directly and separately
register char or block ops.  There is no parent/child relation, no bus or
class, no driver binding, no hotplug event, no automatic node create/remove,
and no sysfs tree.  Linux tools (`mdev`, `udev`, `lsusb`, `lspci`, `ip`,
`ethtool`, hwmon readers) expect these.

**Plan:** implement the core described in [sysfs-plan.md](sysfs-plan.md):
`kobject`/`kset`/`attribute`, `device`, `bus_type`, `device_driver`, `class`,
`device_add`/`device_del`, `driver_register`/`bind`/`unbind`, class device
links, `dev_t` allocation and `kobject_uevent`.  Drivers migrate from direct
devfs calls to device registration.  A compatibility bridge may keep devfs
node creation working during migration, but new UAPI paths must be driven by
the device model.  Device remove must synchronously remove sysfs entries,
uevent, devtmpfs nodes, resources and open-file references.

### 2.3 ioctl ABI is only partially Linux-shaped

Current audit:

- Linux constants exist for TTY, fbdev and APM, but several are hand-copied
  rather than included from the vendored headers.  `rtc.c` defines a private
  `IOCTL_RTC_GET_TIME`; `block.c` defines private `BLOCK_IOCTL_MEDIA_UPDATE`,
  `GET_SECTORS`, `GET_MEDIA`; `pcspk.c` defines private `IOCTL_PCSPK_*`;
  `tty.c` defines `TTY_IOCTL_CLEAR/SET_FG/GET_FG` as `0x1..0x3`.
- `tty.c` defines `VT_GETACTIVE=0x5601`, colliding with Linux `VT_GETMODE`
  (`0x5601`); the custom VT ioctl numbers must be removed or moved behind a
  private, non-default mechanism.
- `random.c`'s `RNDGETENTCNT` returns the entropy count as the syscall return
  value instead of writing an `int` through the pointer argument; this is a
  concrete Linux ABI violation and silently breaks `add_key`/`rng-tools`-style
  readers.
- `fbdev_ioctl` defaults to `-EINVAL`; Linux uses `-ENOTTY` for unknown
  commands and `-EINVAL` for malformed known requests.
- Many handlers return `-1` rather than a Linux errno; on block/char failure
  this can collapse to `-EIO` or `-ENOENT` at the VFS boundary.
- `read`/`write` length and copy errors are inconsistently propagated; `ioctl`
  handlers sometimes copy directly without checking the full structure size.
- 32-bit i386 structures must be used consistently; do not use compiler
  padding assumptions for wire structures.  `compat_ioctl` equals native on
  i386, but time64/newer commands must not be silently mis-decoded.

**Plan:** make `include/uapi` (or a small generated wrapper around
`third_party/linux-uapi`) the only source of ioctl numbers and structures.
Delete every private `IOCTL_*` definition from the public driver headers.
Validate `_IOC` direction/size, check `copy_from_user`/`copy_to_user` result,
return Linux errno values, and add a driver-specific ioctl dispatch table
that rejects unknown commands with `-ENOTTY`.  All user pointers must be
validated before touching device state; privileged ioctls use the capability
classes from [linux-cap.md](linux-cap.md).  Add a unit/golden test that asserts
numeric values and structure sizes against the vendored Linux headers.

### 2.4 Mount options and filesystem metadata hooks are missing

`fs_mount_ex()` receives MS flags but not the Linux mount `data` string; every
filesystem currently ignores `uid=`, `gid=`, `umask=`, `iocharset=`, `acl`,
`errors=`, journal options, and `ro`/`rw` remount.  The VFS `stat_t` has only
32-bit `size`, no `rdev`, `nlink`, `blksize`, `blocks` or `dev`; `fs_ops` has
no per-inode xattr/ACL, `FS_IOC_*`, `fiemap`, `fallocate`, quota or `sync_fs`
hooks.  These prevent a filesystem from claiming Linux UAPI parity even if its
on-disk writer works.

**Plan:** widen VFS offsets/sizes to 64 bits, extend `stat_t` and
`fs_statfs_t` to Linux fields, pass parsed MS flags and a bounded mount-data
string to each filesystem, add `statfs`/xattr/ACL/ioctl/file-flag hooks, and
implement a common per-inode xattr layer backed by the filesystem (not the
current global path-keyed in-memory store).  This is a prerequisite for the
ext2/3/4, FAT/exFAT and ISO work in section 5.

### 2.5 Resource, lifecycle and error-mapping gaps

- PCI BAR claims are 32-bit only; there is no bridge window assignment,
  64-bit BAR, MSI-X, PCIe capability/AER/hotplug support (section 4.1).
- Block I/O is synchronous write-through with one 512-byte logical sector
  model: no request queue, cache writeback/barriers, discard, 4K-sector or
  media-change state machine.  `BLK*`, `HDIO_*`, `CDROM*`, `FD*` and `SG_IO`
  ioctls are essentially absent.
- Floppy is polled on IRQ6, has no media-change notification semantics and
  exposes only private reprobe ioctls.
- RTC has no alarm/periodic interrupts, no `RTC_RD_TIME`/`RTC_SET_TIME` class
  ioctls, no `/proc/driver/rtc` or `/sys/class/rtc`.
- ACPI exports only custom `/proc/acpi`/`/proc/acpi_sleep` text; Linux
  power_supply/thermal classes and `/sys/power` are absent.
- Network has no ethtool/MII ioctl path, no sysfs netdev attributes and a
  minimal netdev statistics set.
- The keyboard/mouse `ioctl` implementations unconditionally return `-ENOTTY`;
  there is no evdev/input core, no EVIOC* API and no `/dev/input/event*`.

### 2.6 Interrupt/DMA/resource UAPI is incomplete

Linux exposes IRQ and resource ownership through `/proc/interrupts`,
`/proc/ioports`, `/proc/iomem`, `/sys/devices/system/...` and PCI sysfs
resource files.  Current resource tables are internal only; PCI INTx/PIRQ/MSI
allocation and ACPI GPE/SCI ownership are not visible to userland.  Add these
views as part of the procfs/sysfs work and ensure driver probe failures
release IRQs, DMA channels and BAR claims in reverse order.

## 3. Current driver inventory and detailed audit

Each subsection lists what exists, the Linux ABI target and the work required.
"Nodes" refers to the current tree; the target numbering is in section 2.1.


Audit coverage matrix (every currently implemented driver component):

| Component | Source files | Current public UAPI state | Detailed plan |
| --- | --- | --- | --- |
| PCI host bridge | `driver/pci/pci.c` | config/BAR/MSI/INTx internal; no PCI sysfs/procfs | §3.1, §4.1 |
| Block core/cache | `driver/block/block.c`, `cache.c` | private block IDs and 3 private ioctls; no Linux block ioctls | §3.2 |
| Partitions | `part_mbr.c`, `part_gpt.c` | MBR/EBR/GPT parsing; no BLKRRPART/BLKPG/sysfs | §3.2 |
| IDE/ATA + ATAPI CD | `driver/block/ide.c` | `/dev/hda*`, `/dev/cd0`; no HDIO/CDROM/SG_IO | §3.3 |
| AHCI SATA | `driver/block/ahci.c` | `/dev/sda*` internal IDs; no sd/sg/SCSI UAPI | §3.4 |
| Floppy | `driver/block/floppy.c` | `/dev/fd0*`; private media ioctls only | §3.5 |
| RTL8139 Ethernet | `driver/net/rtl8139.c` | socket ABI core; no ethtool/MII/netdev sysfs | §3.6 |
| VGA/VT/TTY console | `driver/char/tty.c`, `vga.c`, `video.c` | VT/Termios subset + private VT ioctls; no console/devpts/KD | §3.7 |
| Serial UART + tty | `driver/char/serial.c`, `serial_tty.c` | `/dev/ttyS*`/`serial*`, polled; no TIOCGSERIAL etc. | §3.7, §3.9 |
| Framebuffer/VBE/gfxcon | `driver/video/fbdev.c`, `fb.c`, `vbe.c`, `gfxcon.c`, `font8x16.c` | fbdev ioctls partial, wrong major; no graphics sysfs | §3.7 |
| PS/2 keyboard/mouse | `driver/char/kbd.c`, `mouse.c` | private byte nodes; ioctl `-ENOTTY`; no input core/evdev | §3.8 |
| RTC | `driver/char/rtc.c` | private GET_TIME ioctl; no RTC class/alarm/sysfs | §3.10 |
| Random | `driver/char/random.c` | xorshift nodes; broken RNDGETENTCNT; no sysctl/sysfs | §3.11 |
| Misc/mem, kmsg, PC speaker | `driver/char/miscdev.c`, `kernel/kmsg.c`, `pcspk.c` | private char IDs; no /dev/full; private pcspk node | §3.11 |
| ACPI/AML/power/APM | `driver/acpi/*.c` | custom `/proc/acpi` and `/proc/acpi_sleep`; APM private ID | §3.12 |
| Timers/clocksource/IRQ | `arch/ia32/time/timer.c`, `clock.c`, `lapic*.c`, `irq.c` | custom `/dev/pit0`; no clocksource/IRQ UAPI views | §3.12 |
| Filesystems | `fs/ext2`, `minix3`, `fat`, `iso9660`, `bootvol`, `devfs`, `procfs`, `tmpfs` | classic ext2, minix3, FAT, PVD-only ISO; see §5 | §5 |
| Pseudo filesystems | `fs/procfs`, `devfs`, `tmpfs` | procfs partial; no sysfs; devfs private nodes | §5.5, procfs/sysfs plans |

### 3.1 PCI and PCIe host bridge

Files: `driver/pci/pci.c`, `include/driver/pci/pci.h`,
`driver/acpi/tables.c` (MADT only today).

Current: PCI config access via I/O ports `0xCF8`/`0xCFC`; scan of
all 256 buses × 32 slots × 8 functions; vendor/device/class/revision, six
32-bit BARs, subsystem IDs, interrupt line/pin; BAR sizing and a flat claimed
resource table; PIRQ link lookup and INTx routing; capability-chain walk;
32-bit/64-bit MSI programming (single vector, address `0xFEE00000`).
No PCIe ECAM/MMCONFIG, no ACPI MCFG parsing, no PCIe capability decoding, no
MSI-X, no 64-bit BAR handling, no bridge/subordinate-bus discovery or window
assignment, no ROM BAR, no hotplug, no power management (D3hot/D3cold),
no AER, no ASPM/L1, no ARI/SR-IOV, no FLR, no secondary bus reset, and no
PCI sysfs or procfs UAPI.  Bar claims are 32-bit only.  Function-level reset
and error containment are absent.

Plan: see section 4.1.  Driver-visible API will grow a `pci_dev` abstraction
(segment/bus/device/function, config accessor abstraction, 64-bit BARs,
resource list, MSI/MSI-X descriptor, PCIe link state) and the existing
`rtl8139`, `ide`, `ahci`, `uhci`, `ohci`, `ehci` drivers migrate to it.
UAPI: `/sys/bus/pci/{devices,drivers}` tree, per-device `vendor`, `device`,
`class`, `revision`, `irq`, `resource`, `resourceN`, `config`, `uevent`,
`driver`/`modalias`; `/proc/bus/pci/devices`; `/proc/iomem`/`ioports`.

### 3.2 Block core, cache and partition tables

Files: `driver/block/block.c`, `cache.c`, `part_mbr.c`, `part_gpt.c`.

Current: block devices registered by integer `prim_id`; 512-byte `bread`/
`bwrite`; 64-entry write-through LRU; partition scans MBR/EBR (primary 1-4,
logical 5+) and GPT (protective MBR, header/entry CRC, GUID type mapping);
one partition block device per disk; no request queue, no I/O barriers, no
discard/zero-out, no 4K logical-sector support, no flush-cache command, no
removable-media state machine beyond the floppy probe, no partition-rescan
ioctl, no `BLKPG`, no `BLKRRPART`, no read-only state locking, no sysfs block
class and no `/proc/partitions`/`diskstats`.

UAPI target: Linux block ioctl classes shared by `/dev/hd*`, `/dev/sd*`,
`/dev/sr*`, `/dev/fd*`: `BLKROSET/BLKROGET`, `BLKROTATIONAL`, `BLKSSZGET`,
`BLKPBSZGET`, `BLKBSZGET/SET`, `BLKGETSIZE`, `BLKGETSIZE64`, `BLKRRPART`,
`BLKPG` (ADD/DEL/RESIZE with `blkpg_ioctl_arg`), `BLKFLSBUF`, `BLKDISCARD`, `BLKZEROOUT`, `BLKSECTGET`, `BLKSECDISCARD` where applicable;
media-specific ioctls in 3.3-3.5.  `statfs`, partition names, modes and
`/sys/block/<disk>/...` plus `/proc/partitions`, `/proc/diskstats`,
`/sys/class/block`, `/sys/dev/block`.

Plan: add a `gendisk`/`block_device` model with 64-bit sector addressing,
logical/physical sector size, read-only/removable flags, capacity, partition
objects and openers; retain a synchronous fallback queue initially, then add
request merging, write-back with explicit flush/barriers and discard.  Add
Linux minor allocation for IDE/SATA/USB/SCSI/CD/floppy; implement partition
rescan (`BLKRRPART`), `BLKPG` and media-change revalidation; add sysfs block
attributes (`dev`, `size`, `ro`, `removable`, `stat`, `queue/*`,
`partition`, `start`, `holders`, `slaves`, `device` symlink, `uevent`);
implement `/proc/partitions` and `/proc/diskstats`.  No `loop` or device-mapper
driver is planned; `swapon` file/partition paths stay as they are.

### 3.3 IDE/ATA and ATAPI CD-ROM

Files: `driver/block/ide.c`, `include/driver/block/ide.h`.

Current: PCI IDE class 01/01 native BARs and legacy ports; master/slave
IDENTIFY; PIO, LBA28/LBA48, single-PRDT bus-master DMA with PIO fallback;
ATAPI packet READ(10) DMA/PIO and READ CAPACITY only; no IRQ-driven hotplug,
no ATAPI eject/lock, no cache flush, no SMART/pass-through, no I/O error
recovery, no PIO timing modes, no transfer-mode ioctls, no CD audio, no
`/dev/sr0` compatibility nodes.

Linux UAPI target:

- ATA disk as `/dev/hdX` major 3 with block ioctls plus legacy `HDIO_*`:
  `HDIO_GETGEO` (`hd_geometry`), `HDIO_GET_IDENTITY` (`hd_driveid`),
  `HDIO_DRIVE_CMD`, `HDIO_DRIVE_TASK`, `HDIO_DRIVE_TASKFILE`,
  `HDIO_DRIVE_RESET`, `HDIO_GET_DMA/SET_DMA`, `HDIO_GET_UNMASKINTR`,
  `HDIO_GET_MULTCOUNT`, `HDIO_GET_KEEPSETTINGS`, `HDIO_GET_32BIT` where
  meaningful; wrong device type/mode returns `-ENOTTY`/`-EINVAL` as Linux.
- ATAPI CD-ROM as `/dev/sr0` (major 11) with `CDROM_GET_CAPABILITY`,
  `CDROM_GET_MCN`, `CDROMREADTOCHDR`, `CDROMREADTOCENTRY`,
  `CDROMREADTOCHDR`, `CDROM_DRIVE_STATUS`, `CDROM_DISC_STATUS`,
  `CDROMEJECT`, `CDROMCLOSETRAY`, `CDROM_LOCKDOOR`, `CDROMREADRAW`,
  `CDROMREADMODE1/MODE2`, `CDROM_SEND_PACKET`, `CDROM_SET_SPEED`,
  `CDROM_GET_UPC`, and `SG_IO` (`sg_io_hdr_t`) for pass-through.  The
  cleanest implementation is a small SCSI request layer shared with USB
  mass storage and AHCI (section 4.2), with an ATAPI transport behind
  `sr`/`sg`.
- Common block ioctls from 3.2 and `SG_IO` on `/dev/sgN` (major 21) if a
  generic SCSI node is exposed.

Plan: add command timeout/status/error-normalization, IDENTIFY data cache,
`HDIO_*` dispatch and ATAPI packet pass-through, flush-cache (`FLUSH CACHE`),
locks/eject/media-change and `SG_IO`/CDROM ioctls.  Use `hdparm`, `eject`,
`cdrecord`/`genisoimage`-style probes and custom QEMU tests; CD media must
be replaceable at runtime and show the change through `CDROM_DRIVE_STATUS`
and media-change uevents.

### 3.4 AHCI SATA

Files: `driver/block/ahci.c`, `include/driver/block/ahci.h`.

Current: PCI SATA class 01/06, per-port command list/FIS, 128 KiB DMA bounce
buffer, IDENTIFY, LBA48/LBA28 DMA read/write, port IRQ with poll fallback,
disabled without a calibrated TSC.  No NCQ, no MSI-X, no ATAPI, no port
multiplier/FIS switching, no hotplug, no flush-cache/discard, no 4K-sector
support, no error recovery, no SCSI `sd` semantics, no partition nodes with
Linux minor layout.

UAPI target: `/dev/sd[a-z]` and `/dev/sd[a-z][1-15]` (major 8, minor stride 16)
with the block ioctls of 3.2 and `SG_IO`/`/dev/sgN`; sysfs
`/sys/class/scsi_host/hostN`, `/sys/block/sdX/device`, `/sys/class/scsi_device`,
`/sys/bus/scsi`; hotplug/remove uevents; `hdparm`, `smartctl` (SG_IO),
`blkid`, `fdisk`/`parted` (BLKGETSIZE64/BLKRRPART), `e2fsck` over a QEMU
SATA disk.

Plan: add a shared SCSI disk/request layer (TA ATA translation, SAT), NCQ
(read/write FPDMA queued commands, tag allocation, completion tracking) as a
performance step after basic parity, ATAPI support, SATA hotplug via port
connect change, flush/discard/zero-out (TRIM), 64-bit physical addresses for
bounce buffers, MSI/MSI-X when available, and full error recovery/reset.
AHCI should become the reference SATA path; IDE remains the fallback for
legacy machines.

### 3.5 Floppy

Files: `driver/block/floppy.c`.

Current: FDC/drive A/B, DMA channel 2, 512-byte bounce below 16 MiB, polled
FDC (no IRQ6), lazy media/format detection for eight MFM formats, raw sector
read/write through the block layer, media-update private ioctl in block.c.
No format/verify/raw-command ioctls, no motor/eject or drive parameter state,
no non-blocking media-change semantics, no `FD*` ioctl path.

UAPI target: `/dev/fd0`, `/dev/fd1` (major 2:0/1), block ioctls plus Linux
floppy ioctls: `FDGETPRM`, `FDSETPRM`, `FDDEFPRM`, `FDGETFDCSTAT`,
`FDGETDRVSTAT`, `FDPOLLDRVSTAT`, `FDGETDRVPRM`, `FDSETDRVPRM`, `FDGETDRVTYP`,
`FDCLRPRM`, `FDFLUSH`, `FDRESET`, `FDTWADDLE`, `FDEJECT`, `FDRAWCMD`,
`FDGETMAXERRS`, `FDSETMAXERRS`, `FDDMASETUP`, and `BLK*` where applicable.
Media change must invalidate partition/media state and generate change
events; a no-media open follows Linux behavior (`ENXIO`/`ENOMEDIUM`).

Plan: add IRQ6 completion with poll fallback, a proper command state machine,
format/verify/raw-command support, geometry/parameter ioctl table,
`floppy=...` mount/boot options and media-change semantics.  Tests: QEMU
`-fda`/`-fdb` with 1.44 MB and 720 KB images, `dd`, `mtools`, `floppy` ioctl
probe, media swap via QEMU monitor.

### 3.6 RTL8139 Ethernet and netdev UAPI

Files: `driver/net/rtl8139.c`, `net/socket.c`, `net/net.c`.

Current: RTL8139 PCI NIC with 4 TX descriptors and an RX ring; MAC setup,
basic TX/RX, interrupt handling, link message; netdev `iface` has IP/MTU/stats
filled only for counters the core uses.  No automatic negotiated
speed/duplex reporting, no MII/EEPROM access, no multicast filter or
promiscuous/allmulti update, no statistics beyond a small set, no ethtool
ioctl, no netdev sysfs, no `/proc/net/*` views, no WOL/PM, no VLAN or
checksum offload, no NAPI-style RX budget (single-CPU), no carrier/operstate
state machine.

UAPI target: socket ABI is already present; for this driver add:

- `SIOCGIFCONF`, `SIOCGIFINDEX`, `SIOCGIFFLAGS/SIOCSIFFLAGS`, `SIOCGIFADDR`,
  `SIOCSIFADDR`, `SIOCGIFNETMASK`, `SIOCSIFNETMASK`, `SIOCGIFBRDADDR`,
  `SIOCGIFHWADDR`, `SIOCSIFHWADDR` (if hardware permits), `SIOCGIFMTU`,
  `SIOCSIFMTU`, `SIOCGIFMAP`, `SIOCGIFMETRIC`, `SIOCGIFTXQLEN`,
  `SIOCSIFTXQLEN`, `SIOCADDMULTI`, `SIOCDELMULTI`, `SIOCSIFPFLAGS`.
- `SIOCETHTOOL` with `ETHTOOL_GLINK`, `GDRVINFO` (`driver="8139too"`),
  `GSETTINGS` (speed/duplex/autoneg), `GSTATS` and `GSTRINGSETS`/`GSTRINGS`
  (Linux `struct ethtool_stats`/`strings`), `GFEATURES`/`SFEATURES` for
  supported offloads, `GEEPROM`/`GEEPROM_DATA` if the EEPROM is readable,
  `GMIIPHY`/`GMIIREG`/`SMIIREG` where MII is accessible; unsupported
  commands return `-EOPNOTSUPP` exactly as Linux.
- sysfs `/sys/class/net/eth0`: `address`, `addr_len`, `addr_assign_type`,
  `broadcast`, `carrier`, `dev_id`, `dev_port`, `duplex`, `flags`, `ifindex`,
  `iflink`, `link_mode`, `mtu`, `name_assign_type`, `netdev_group`,
  `operstate`, `speed`, `tx_queue_len`, `type`, `uevent`, `statistics/*`,
  `device` symlink; `/proc/net/{dev,arp,route,netstat,raw,tcp,udp,...}`;
  `/sys/class/net/lo` similarly.
- Linux driver identity (`8139too`) and PCI modalias/uevent so `udev`/`mdev`
  bind it the same way.

Plan: implement ndo-style netdev hooks (`open`, `stop`, `xmit`,
`set_rx_mode`, `set_mac_address`, `change_mtu`, `do_ioctl`, `get_stats`,
`get_drvinfo`, `get_link_ksettings`, `get_ethtool_stats`, `get_sset_count`,
`get_strings`), program RTL8139 multicast hash registers and promiscuous
mode, expose carrier/speed/duplex from link status, and add netdev sysfs and
procfs views.  Tests: QEMU `-netdev user -device rtl8139`; `ifconfig`, `ip`,
`ethtool`, `mii-tool`, `cat /sys/class/net/eth0/*`, `ping`, DHCP; negative
ethtool command tests.

### 3.7 VGA text console, VT/TTY and serial console

Files: `driver/char/tty.c`, `video.c`, `vga.c`, `serial_tty.c`,
`include/driver/char/termios.h`, `video.md`.

Current: 12 VTs (`tty1`..`tty12`) plus `/dev/tty0`; VGA/graphics console;
termios line discipline; session/foreground pgrp; ANSI/VT100 parser; POSIX
termios ioctls listed in video.md; private `VT_GETACTIVE/SETACTIVE/GETCOUNT`;
`/dev/tty0` minor 0xf0; `/dev/console`, `/dev/tty`, `/dev/ptmx` and
`/dev/pts` are absent.  No `KD*` keyboard/console ioctls, no Linux `VT_*`
full set, no `KDFONTOP`, no `TIOCGETD/TIOCSETD`, `TIOCEXCL/NXCL`, `TIOCSTI`,
`TIOCCONS`, `TIOCLINUX`, `TIOCGDEV`, `TIOCPKT`, `TIOCGPTPEER`,
`TIOCSER*`, no `/dev/vcs*`/`vcsa*`, no `/proc/consoles`, `tty/drivers`.
Virtual console count is limited to 12 and switching is a direct function
rather than Linux VT semantics (`VT_ACTIVATE` + `VT_WAITACTIVE`, allocation).

UAPI target: Linux tty/console class: `/dev/tty` (5:0), `/dev/console` (5:1),
`/dev/tty0..tty63` (4:0..63), `/dev/ttyS0..` (4:64+), `/dev/ptmx` (5:2) +
devpts `/dev/pts/N`; full termios and Linux `TC*`/`TIOC*` set; VT/KD ioctls
(`VT_OPENQRY`, `VT_GETMODE`, `VT_SETMODE`, `VT_GETSTATE`, `VT_ACTIVATE`,
`VT_WAITACTIVE`, `VT_RELDISP`, `VT_DISALLOCATE`, `VT_RESIZE`, `VT_RESIZEX`,
`KDGETMODE`/`KDSETMODE`, `KDGKBMODE`/`KDSKBMODE`, `KDGKBLED`/`KDSKBLED`,
`KDGETLED`/`KDSETLED`, `KDSKBENT`/`KDGKBENT`, `KDSKBSENT`/`KDGKBSENT`,
`KDGETKEYCODE`/`KDSETKEYCODE`, `KDGKBFONT`/`KDSKBFONT`, `KDFONTOP`,
`KDMKTONE`, `KIOCSOUND`, `KDGETMODE`; exact numbers from Linux headers).
Current private `0x5601..` numbers must go because they collide.

Plan: grow to Linux's up to 63 VTs (`tty1`..`tty63`, with `tty0` as active console; `vt.default_red` etc not mandatory),
implement Linux VT state machine and KD ioctl table, `/dev/console` and
`/dev/tty` device routing, `TIOCEXCL/NXCL`, `TIOCGETD/SETD`, `TIOCSTI`,
`TIOCCONS`, `TIOCLINUX`, `TIOCGDEV`, `TCXONC`/`TCFLSH` full semantics,
`/dev/vcs`, `/dev/vcsa`, `/dev/vcsu` snapshot devices, `/proc/consoles`,
`/proc/tty/drivers`, `/proc/tty/ldiscs`, `/sys/class/tty`, `/sys/class/vtconsole`,
`/sys/devices/virtual/vtconsole`.  Implement a `tty_struct`/ldisc layer and
devpts plus PTY master/slave (`pty`, `TIOCSPTLCK`, `TIOCGPTN`, `TIOCGPKT`,
`TIOCPKT`, `TIOCGPTPEER` is post-2.6.32 — list as optional extension).
Keyboard/mouse evdev is in 3.8.

Tests: serial shell regression already exists (`serial_shell_test.py`); add
`stty`, `openvt`, `chvt`, `fgconsole`, `setfont`, `showkey`, `kbd_mode`,
`setleds`, `vcs` cat/dump, PTY tests (`script`, `expect`/`ssh`-style pty),
`TIOCGWINSZ`/SIGWINCH, `TIOCSPGRP`/`TIOCGPGRP`, `TIOCSCTTY`.

### 3.8 PS/2 keyboard and mouse / input subsystem

Files: `driver/char/kbd.c`, `mouse.c`, `include/driver/char/kbd.h`.

Current: 8042 keyboard IRQ1, scan set 1, modifiers, ASCII/control stream
`/dev/kbd0`, a separate byte-stream `/dev/input0` emitting Linux
`struct input_event` (EV_KEY), Ctrl+Alt+F1..F12 VT switching.  PS/2 mouse
IRQ12 packet parsing, `/dev/mouse` byte stream.  Both `ioctl` handlers return
`-ENOTTY`; no evdev, no mousedev, no input core, no LEDs/repeat,
no EVIOC* ioctls, no key-bit state or abs/rel axes, no `mousedev` protocol,
no sysfs/procfs input devices.

UAPI target: Linux input subsystem with `serio` bus (`i8042`), input devices
and handlers: `/dev/input/event0..N` major 13 minor 64+N (evdev), `/dev/input/mice`
minor 63 and `/dev/input/mouse0..` minor 32+ (mousedev), optional
`/dev/input/js*` not planned; `/sys/class/input/{eventN,mouseN,mice,inputN}`,
`/sys/bus/serio/{devices,drivers}`, `/sys/devices/platform/i8042/serio*/...`;
`/proc/bus/input/devices`.  EVIOC API (2.6.32 baseline):
`EVIOCGVERSION`, `EVIOCGID`, `EVIOCGREP`/`EVIOCSREP`, `EVIOCGKEYCODE`/
`EVIOCSKEYCODE`, `EVIOCGNAME`, `EVIOCGPHYS`, `EVIOCGUNIQ`, `EVIOCGPROP`,
`EVIOCGMTSLOTS`, `EVIOCGKEY`, `EVIOCGLED`, `EVIOCGSND`, `EVIOCGSW`,
`EVIOCGBIT`, `EVIOCGABS`, `EVIOCSABS`, `EVIOCGRAB`, `EVIOCREVOKE`,
`EVIOCGMASK`/`EVIOCSMASK`, `EVIOCSCLOCKID`, `EVIOCSFF`, `EVIOCRMFF`,
`EVIOCGEFFECTS` (force-feedback only if hardware; otherwise `-ENOTTY`).
Read returns `struct input_event` records; `poll` reports `POLLIN`/`POLLERR`.

Plan: implement an input core (`input_dev`, `input_event`, EV_SYN/EV_KEY/
EV_REL/EV_ABS/EV_LED/EV_SND, key/rel/abs bitmaps), serio bus and i8042
controller/driver, evdev and mousedev handlers, keyboard LEDs/repeat/rate and
`EVIOC*` ioctls; map PS/2 scan codes to Linux `KEY_*`/`BTN_*` codes (current
keyboard driver has its own table); emit `EV_SYN`; expose sysfs/procfs; remove
`/dev/kbd0`, `/dev/input0`, `/dev/mouse` from public UAPI (optional non-UAPI
legacy aliases only if needed).  Mouse wheel/extra buttons map to REL_WHEEL/
BTN_SIDE/BTN_EXTRA.  Add tests with `evtest`-style reader, `showkey`,
`setleds`, `/proc/bus/input/devices`, `/sys/class/input`, QEMU `usb-kbd`/
`usb-mouse` once USB is present.

### 3.9 Serial 16550 UART

Files: `driver/char/serial.c`, `serial_tty.c`, `include/driver/char/serial.h`.

Current: up to four UARTs; PCI UARTs first then legacy COM1-4; polled I/O at
115200 8N1, no UART IRQ, MMIO UARTs skipped; `/dev/serial0..3` char 10..13 for
kernel log/low-level and `/dev/ttyS0..3` char 17..20 for line discipline.
No baud-rate programming beyond init, no modem status interrupts, no
`TIOCGSERIAL`/`TIOCSSERIAL`, `TIOCGICOUNT`, `TIOCMIWAIT`, `TIOCSER*`, no
`/proc/tty/driver/serial`, `/sys/class/tty/ttyS*`.

UAPI target: `/dev/ttyS0..` major 4 minor 64+; standard console tty ioctls
from 3.7; serial-specific: `TIOCGSERIAL`, `TIOCSSERIAL`, `TIOCSERCONFIG`,
`TIOCSERGWILD`, `TIOCSERSWILD`, `TIOCGICOUNT`, `TIOCMIWAIT`, `TIOCSERGETLSR`,
`TIOCSERGETMULTI`, `TIOCSERSETMULTI`, `TIOCMGET/SET/BIS/BIC` with real modem
status/control; `TIOCGDEV`; `TCGETS2`/`TCSETS2` are post-2.6.32 extensions
(optional, use standard termios first); `/proc/tty/drivers`,
`/proc/tty/driver/serial`; sysfs `/sys/class/tty/ttyS0/{dev,type,line,
port,irq,uartclk,flags}`, `device` symlink; `/dev/serial*` are not Linux
node names (remove/alias).

Plan: IRQ-driven 16550 driver (RX/TX FIFO, line-status, modem-status), baud
divisor programming from termios, flow control (`CRTSCTS`, `IXON`),
`serial8250`-compatible ioctl set and counters, sysfs/procfs; keep early
polled console before IRQ init and shared with the tty line discipline.
Tests: serial shell test; `stty -F /dev/ttyS0`, `setserial`, `statserial`,
loopback/null-modem on two QEMU serial ports.

### 3.10 RTC

Files: `driver/char/rtc.c`.

Current: CMOS read at init, UIP wait, boot time + RAM offset; `/dev/rtc0` char
4:0; only private `IOCTL_RTC_GET_TIME` returning seconds; no write/set,
no alarm/periodic/update interrupts, no RTC class, no `/proc/driver/rtc`.
RTC year assumes 2000-2099; no century register.

UAPI target: `/dev/rtc0` major 254:0 and `/dev/rtc` compatibility
(10:135 or symlink); Linux `rtc_ioctl` numbers from
`linux/rtc.h`: `RTC_AIE_ON/OFF`, `RTC_UIE_ON/OFF`, `RTC_PIE_ON/OFF`,
`RTC_ALM_READ/SET`, `RTC_ALM_SET`, `RTC_RD_TIME`, `RTC_SET_TIME`,
`RTC_IRQP_READ/SET`, `RTC_EPOCH_READ/SET`, `RTC_WKALM_RD/SET`,
`RTC_WKALM_SET`, `RTC_VL_READ`, `RTC_VL_CLR`, `RTC_IRQP_SET`, `RTC_EPOCH_*`;
`/sys/class/rtc/rtc0/{dev,name,date,time,since_epoch,wakealarm,max_user_freq,
hctosys,uevent}`; `/proc/driver/rtc`; `hwclock` must work both directions;
alarm/update/periodic IRQs via ACPI/HPET/PIT or RTC IRQ8; UIP; BCD/binary,
24h/12h, DS1307/ACPI century if available.

Plan: add full RTC core/class, interrupt framework (RTC IRQ or HPET/RTC
emulation for alarm), time set with CMOS write and offset invalidation, alarm/
wake capabilities reflected by `RTC_FEATURE_*`; implement ioctl dispatch with
Linux error codes; add `/proc/driver/rtc` and sysfs attributes.  Tests:
`hwclock -r`/`-w` in QEMU, `rtcwake`-style alarm read, `cat
/sys/class/rtc/rtc0/date`, `RTC_RD_TIME`/`RTC_SET_TIME`, bad-pointer EFAULT.

### 3.11 Random, misc/mem, kmsg and PC speaker

Files: `driver/char/random.c`, `miscdev.c`, `kernel/kmsg.c`, `pcspk.c`,
`char.h`.

Current: xorshift128 PRNG seeded from RTC/PIT/kernel address/IRQ jitter;
`/dev/random` and `/dev/urandom` always non-blocking/readable; `RNDGETENTCNT`
returns the value as the return code (wrong); no `RNDADDENTROPY`,
`RNDZAPENTCNT`, `RNDCLEARPOOL`; `/dev/null` and `/dev/zero` registered at
private IDs; `/dev/full` absent; `/dev/kmsg` private ID 16; `/dev/vga0`,
`/dev/pit0`, `/dev/pcspk` are private character devices; no `/dev/mem`/
`/dev/port`; no random sysfs/procfs.

UAPI target:

- `/dev/null` 1:3, `/dev/zero` 1:5, `/dev/full` 1:7, `/dev/random` 1:8,
  `/dev/urandom` 1:9, `/dev/kmsg` 1:11; `/dev/mem` 1:1, `/dev/kmem` 1:2,
  `/dev/port` 1:4 only if we choose to implement them (recommended: omit
  `/dev/kmem`; add read-only `/dev/mem`/`/dev/port` only after a security
  review, otherwise do not create the nodes rather than expose half-ABI).
- Random ioctls with correct pointer semantics: `RNDGETENTCNT` writes `int`
  via `arg`; `RNDADDENTROPY` (`struct rand_pool_info`), `RNDZAPENTCNT`,
  `RNDCLEARPOOL`; `getrandom(2)` flags/blocking semantics; `/dev/random`
  blocking until initialized/entropy available and `/dev/urandom` nonblocking;
  Linux CSPRNG-quality output (ChaCha20-based), input pool and output pool
  accounting; `/proc/sys/kernel/random/{boot_id,uuid,entropy_avail,poolsize,
  write_wakeup_threshold}` and `/sys/class/misc/random` (and urandom) `/dev`,
  `uevent`.
- `/dev/kmsg` Linux record format and `EPIPE`/`EAGAIN` open semantics,
  `/sys/kernel/debug`? no; `/proc/kmsg` (read-only, root) and `dmesg`/`syslog`.
- PC speaker: Linux has no `/dev/pcspk`; implement `KDMKTONE`/`KIOCSOUND` on
  the console/TTY and an input device with `EV_SND`/`SND_TONE`/`SND_BELL` as
  appropriate, plus `/sys/devices/platform/pcspkr` (and `input` class).
- `/dev/full` returns `-ENOSPC` on write and zeros on read like Linux.

Plan: replace xorshift with a ChaCha20 CRNG plus entropy pool and proper
blocking/wakeup; fix ioctl copy semantics; implement `/dev/full` and kmsg
format; remove private `/dev/pcspk`/`/dev/pit0`/`/dev/vga0` from public UAPI
and provide Linux console/fbdev/input alternatives.  Add `dmesg`/`klogd`
tests and RNG ioctl tests with pointer/EFAULT/negative paths.

### 3.12 ACPI, power, APM, timers/clocksource and interrupt core UAPI

Files: `driver/acpi/*.c`, `arch/ia32/time/timer.c`, `clock.c`, `lapic.c`, `lapic_timer.c`,
`arch/ia32/irq/irq.c`, `include/driver/acpi/acpi.h`.

Current: ACPI RSDP/RSDT/XSDT/FADT/MADT/AML evaluation; sleep S1/S5, power/
sleep buttons, GPE/EC, battery/AC/thermal/fan values exported through a custom
`acpi_proc_summary()` text file `/proc/acpi`; `/proc/acpi_sleep` accepts
`S1/S5`; `/dev/apm_bios` char 20 with `APM_IOC_STANDBY/SUSPEND/GETINFO`.
No `/sys/class/power_supply`, `/sys/class/thermal`, `/sys/class/hwmon`,
`/sys/power`, `/proc/acpi/{wakeup,info}`, `/proc/apm`; no ACPI thermal/fan
hwmon UAPI; no input device for power/lid buttons; timer UAPI exposes only
custom `/dev/pit0`; no `/proc/interrupts`, `/proc/irq/*`, `/proc/timer_list`,
`/sys/devices/system/clocksource` or `/sys/devices/system/clockevents`.

UAPI target:

- `/sys/class/power_supply/ACAD` (`type=Mains`, `online`, `uevent`) and
  `BAT0`/`BAT1` (type, status, present, capacity, energy_now/full/design,
  power_now, voltage_now, current_now, technology, model_name, manufacturer,
  serial_number, cycle_count when available, `device` symlink).
- `/sys/class/thermal/thermal_zoneN` (type, temp in millidegrees, mode,
  policy, trip_point_*_temp/type, passive, `uevent`) and
  `/sys/class/thermal/cooling_deviceN` if fans are represented as cooling
  devices; ACPI fans may instead be hwmon (`/sys/class/hwmon/hwmonN/
  name=acpitz`/`fan1_input`).  Choose Linux 2.6.32 paths and document both.
- `/sys/power/state` (`freeze standby mem disk`), `/sys/power/disk`,
  `/sys/power/wakeup_count`; S1/S5 implemented, S3/S4 return the same errors
  as Linux without platform support; `/proc/acpi/wakeup`, `/proc/acpi/info`.
- `/dev/apm_bios` as misc 10:134, `APM_IOC_STANDBY/SUSPEND/GETINFO` with
  correct struct; `/proc/apm` fields; no APM BIOS INT 15h calls (documented).
- Input buttons (`EV_KEY`, `KEY_POWER`, `KEY_SLEEP`, `KEY_LID`) via input core.
- IRQ/resource UAPI: `/proc/interrupts` (per-IRQ counts/name), `/proc/irq/N/
  {smp_affinity,node,spurious}`, `/proc/ioports`, `/proc/iomem`,
  `/proc/softirqs`, `/proc/timer_list`, `/sys/devices/system/cpu/cpu0/
  {online,possible,present}`, `/sys/devices/system/clocksource/clocksource0/
  {current_clocksource,available_clocksource}`, `/sys/devices/system/
  clockevents/clockevent0/{name,current_device}`; no SMP per-CPU topology.

Plan: implement Linux power/thermal/hwmon/input class registration and sysfs/
proc views in order (batteries and AC are the highest-value userland UAPI);
expose clocksource/clockevents/IRQ inspection; replace `/proc/acpi` custom
layout with Linux `/proc/acpi` entries while optionally keeping a clearly
non-UAPI compatibility file; fix APM node ID and struct handling.  Tests:
QEMU ACPI battery/AC (if configured), `/sys/class/power_supply` reads,
`acpi`/`upower`-style tools, `/proc/interrupts`, `hwclock`, `/sys/power/state`
write S5, power-button shutdown.

## 4. New bus/driver work: PCIe and USB controllers

### 4.1 PCIe

Current host bridge is conventional PCI only.  Add PCIe in phases, behind the
same `pci_dev` abstraction as conventional PCI:

1. **Configuration access**: parse ACPI MCFG, map ECAM segments, implement
   `pci_read/write` at config offsets with ECAM; fall back to CF8/CFC when no
   MCFG; handle extended config space (0x100-0xFFF) and segment groups.
2. **Enumeration/topology**: walk bridges/root ports, assign/respect
   subordinate bus numbers and bridge windows; enumerate hotplug slots;
   manage BAR resources (32/64-bit memory, I/O, prefetchable, ROM) with
   alignment and window containment; support QEMU `q35` and `pcie-root-port`.
3. **PCIe capabilities**: parse PCIe capability (version, device type, slot,
   link caps/status: speed/width, active state, L0s/L1/ASPM, FLR, ARI,
   SR-IOV), MSI/MSI-X capability/table/PBA and enable/disable/mask; add
   per-device capability walker and a generic `pci_enable_msix()` API.
4. **Interrupts**: MSI/MSI-X vector allocation with per-vector masking;
   INTx swizzling as fallback; route through ACPI _PRT/IO-APIC; no per-CPU
   affinity beyond CPU0; expose `/proc/interrupts` and sysfs.
5. **Power/hotplug/error**: PM capability D0-D3hot, slot control/presence/
   power/latch/command-completed, DLLSC/attention events, AER status/mask and
   recovery policy; bus reset/FLR; remove/rescan; uevent on add/remove.
6. **UAPI**: `/sys/bus/pci/devices/0000:BB:DD.F/{vendor,device,subsystem_vendor,
   subsystem_device,class,revision,irq,local_cpulist,modalias,driver,
   resource,resourceN,config,uevent,enable,rom,reset}`; driver `bind`/
   `unbind`/`new_id`; `/sys/bus/pci/{rescan,devices,drivers}`;
   `/proc/bus/pci/devices`; `/proc/iomem`/`ioports`; config/resource access
   checks (CAP_SYS_ADMIN/CAP_SYS_RAWIO).  QEMU tests use `-machine q35`,
   `-device pcie-root-port` and a PCIe-capable device for config/link/MSI-X
   smoke tests; host `lspci -vv`/sysfs golden output.

### 4.2 USB core and UHCI/OHCI/EHCI host controllers

Current: no USB code, no USB bus, no host controller, no USB class drivers.
Add a USB subsystem with HCD abstraction:

- **USB core**: USB 1.1/2.0 descriptors and chapter-9 requests, device state
  machine (Powered/Default/Address/Configured/Suspended), address assignment,
  endpoint/pipe objects, URB queue and completion, control/bulk/interrupt
  transfers, error handling (STALL, NAK, timeout, babble, CRC, disconnect),
  bandwidth/endpoint validation, root hub emulation, hub class (port reset,
  power, suspend/resume, over-current, remote wakeup, TT for EHCI), device
  add/remove/reset/resume, `usbcore` device registration, sysfs/uevent and
  `/dev/bus/usb/BBB/DDD` usbfs with `USBDEVFS_*` ioctls (`CONTROL`, `BULK`,
  `SUBMITURB`, `DISCARDURB`, `REAPURB`, `REAPURBNDELAY`, `CLAIMINTERFACE`,
  `RELEASEINTERFACE`, `SETINTERFACE`, `SETCONFIGURATION`, `GETDRIVER`,
  `IOCTL`, `RESET`, `CLEAR_HALT`, `DISCONNECT`, `CONNECT`, `RESETEP`,
  `CONNECTINFO`, `HUB_PORTINFO`, `CLAIM_PORT`/`RELEASE_PORT`).
- **UHCI**: PCI I/O BAR4; frame list, QH/TD schedule, 1 ms frames, low/full
  speed, root hub ports, port reset/status/change, PCI legacy support,
  over-current; QEMU `piix3-usb-uhci` (default PC) and built-in `q35` UHCI.
- **OHCI**: PCI MMIO BAR0; HCCA, control/bulk/periodic ED/TD lists, 1 ms/32 ms
  frames, root hub registers, low/full speed, remote wakeup, over-current;
  QEMU `pci-ohci`.
- **EHCI**: PCI MMIO BAR0; capability/operational registers, asynchronous and
  periodic schedules, QH/qTD (iTD/siTD/isochronous optional), high-speed
  480 Mbps, root hub, port owner handoff to UHCI/OHCI for full/low-speed
  devices, MSI/INTx, 32/64-bit addressing (QEMU 32-bit first).  QEMU
  `usb-ehci`.
- **Class drivers**: `usbhub` (root + external hubs via `usb-hub`),
  `usbhid` boot protocol for `usb-kbd`, `usb-mouse`, `usb-tablet` through the
  input/evdev subsystem, `usb-storage` BOT (SCSI transparent) backing `/dev/sd*`
  through the shared SCSI layer, and usbfs passthrough for unbound devices.
  Non-boot HID report descriptors may be parsed in a later phase; no audio,
  isochronous streaming, USB 3.0/xHCI, OTG or gadget support.
- **UAPI/sysfs**: `/sys/bus/usb/{devices,drivers}` with
  `usbN`, `N-X`, `N-X:Y.Z` nodes and `idVendor`,`idProduct`,`bcdDevice`,
  `manufacturer`,`product`,`serial`,`busnum`,`devnum`,`speed`,`maxchild`,
  `bNumInterfaces`,`configuration`,`bConfigurationValue`,`driver`,`modalias`,
  interface `bInterfaceClass`/`bInterfaceNumber`/`driver`; `/sys/bus/usb/
  drivers/usb-storage/{bind,unbind,new_id}`; `/sys/class/input/*` for HID;
  `/sys/block/sd*` for mass storage; `/dev/bus/usb` + usbfs; `/proc/bus/usb/
  devices` legacy text.

Implementation order: USB core + root-hub + UHCI first (simplest controller,
QEMU default), then OHCI, then EHCI, then hub/HID/mass storage, then usbfs
and hotplug/PM.  Each controller gets a HCD operation table so the USB core is
shared.  Tests: QEMU `-machine pc -device piix3-usb-uhci -device usb-ehci`,
`-device pci-ohci`, `-device usb-kbd`, `-device usb-mouse`, `-device
usb-tablet`, `-device usb-hub`, `-device usb-storage,drive=usbdisk` with an
image; verify enumeration, descriptors, sysfs tree, `lsusb`/`usb-devices`,
HID evdev input, block I/O and `e2fsck` on mass storage, usbfs control/bulk
transfers and disconnect/reconnect during transfers.

## 5. Filesystem driver parity plans

The filesystem work is part of the driver plan because filesystems are block
drivers and their UAPI includes mount, statfs, xattrs, ACLs and file ioctls.
The current audit is in `docs/storage.md` and the source; current limits are:
ext2 only (classic block-mapped ext2, journal/extents/64bit refused), minix3
only, FAT12/16/32 only, ISO9660 PVD only.  The common VFS prerequisites are in
section 2.4.

### 5.1 Minix filesystem (v1/v2/v3)

Current: minix3 only (`MINIX3_SUPER_MAGIC` / alternate), 64-byte inodes,
60-char names, 7 direct + single/double/triple indirect zones, 1K/4K blocks,
read/write, hard links, symlinks, mknod, truncate, rename, chmod/chown/utime,
statfs; in-memory bitmaps; no v1/v2, no 2K-block handling audit, no mount
options, no Linux UAPI error/timing details.

Plan: support all Linux Minix variants and mount them through one driver:

- v1: 16-byte inodes, 14-char names, 16-bit zone numbers, 1K blocks, magic
  `0x137F`/`0x138F`; v2: 32-byte inodes, 30-char names, magic
  `0x2468`/`0x2478`; v3: 64-byte inodes, 60-char names, 1K/2K/4K blocks,
  magic `0x4d5a`/`0x4d5b`; correct zone-bitmap/inode-bitmap sizing, firstdatazone,
  log_zone_size and directory `..` semantics; read-only-safe feature checks.
- Implement Linux-compatible file semantics: sparse files/holes, symlink
  length/inode layout, mode/setuid/sticky, uid/gid, atime/mtime/ctime
  (32-bit on-disk), link counts, rename replacement, truncate/unlink orphan
  cleanup, read/write bounds and error codes.
- Mount options: `uid=`, `gid=`, `umask=`, `errors=continue|remount-ro|panic`,
  `check=normal|strict|relaxed`; Linux magic values and `statfs` type;
  `stat`/`statfs` fields; no xattr/ACL/journal (Linux Minix has none).
- Tests: `mkfs.minix -1|-2|-3` variants (1K/2K/4K), `fsck.minix` before/after
  QEMU writes, crash/remount tests, `cp -a`/symlink/hardlink/perms; verify
  `blkid` labels/none and `mount -t minix`.

### 5.2 FAT and exFAT (combined design)

Current FAT: FAT12/16/32, 8.3 + VFAT LFN, create/delete/rename, FSInfo,
DOS timestamps, read-only attribute, chmod/utime synthetic, no exFAT; no
mount options, no shortname policy/upcase/NLS details, no attributes ioctls,
no volume-label UAPI, no FSInfo/backup/mirroring/clean-state completeness, no
large-file/LFN edge cases; only root directory / cluster chains at 512-byte
sector assumptions (audit and generalise to 4K logical sectors if present).

Plan: refactor into a shared FAT-family layer:

- **Shared layer**: boot-sector/volume geometry, sector/cluster/chain
  allocator, FAT12/16/32/exFAT table abstraction, cluster-chain read/write,
  free-count/FSInfo/dirty state, directory entry iteration/add/remove, UTF-16
  filename conversion and upcase tables, attribute/volume-label metadata,
  cache/writeback and fsync.  exFAT reuses the cluster-chain/directory
  allocator and filename conversion, but has its own boot region, entry sets,
  allocation bitmap and no FAT-based free chain.
- **FAT (vfat/msdos)**: complete Linux vfat behavior: 8.3 generation and
  alias/mixed-case/shortname policies, LFN checksum/ordering/corruption,
  long-name lengths/Unicode, volume labels, timestamps (DOS 2-second plus
  local/UTC option), attributes read/write, hidden/system/archive, `FAT_IOCTL_GET_ATTRIB`,
  `FAT_IOCTL_SET_ATTRIB`, `FAT_IOCTL_GET_VOLUME_ID`/label APIs, `FS_IOC_GETFLAGS`/
  `SETFLAGS` mapping, mount options `uid=`, `gid=`, `umask=`, `fmask=`,
  `dmask=`, `allow_utime=`, `iocharset=`, `codepage=`, `utf8=`, `shortname=`,
  `quiet`, `showexec`, `dots`, `flush`, `errors=`, `fat=12|16|32`, `tz=`;
  `statfs` magic MSDOS_SUPER_MAGIC; `sync`/fsync; mount read-only/locking;
  correct `ENOSPC`, `ENAMETOOLONG`, `EEXIST`, `EINVAL` behavior.
- **exFAT**: main/backup boot region validation and boot checksum, FAT and
  cluster heap, allocation bitmap, upcase table, volume label, directory entry
  sets (allocation/stream extension/filename), timestamps with UTC offset,
  valid data length, NoFatChain contiguous flag, file attribute bits;
  read/write/create/delete/rename/truncate; mount options `uid=`, `gid=`,
  `umask=`, `fmask=`, `dmask=`, `iocharset=`, `errors=`, `discard`; Linux
  exfat `statfs` type and no POSIX symlink/hardlink/ownership semantics;
  `fsck.exfat`/`mkfs.exfat` compatibility and refusal of TexFAT/unknown
  incompatible flags.  Combine FAT and exFAT registration under `vfat`/`exfat`
  (and `msdos`) names without code duplication.
- Tests: host `mkfs.vfat`/`mkfs.exfat` images with FAT12/16/32, long names,
  Unicode, multiple subdirectories, 4K sectors; `fsck.vfat`/`fsck.exfat` after
  QEMU mutations; mount options matrix; `FAT_IOCTL_*`, `setfattr` where
  supported, `blkid`, `file`/`mdir`/`mcopy` tools; corrupt LFN/boot/FSInfo
  negative tests.

### 5.3 ext2/ext3/ext4 (unified driver, journaling, ext4 features)

Current ext2: classic block-mapped ext2, 1K/2K/4K blocks, rev0/dynamic inodes
(up to 512 bytes), bitmap allocation, indirect/double/triple blocks, fast
symlinks, linear directories with filetype, rename/unlink/link/chmod/chown/
utime/truncate/statfs; accepts some compat/ro-compat flags; explicitly refuses
journals, extents, 64-bit and other ext3/4 incompatible features; no xattrs
(despite accepting EXT_ATTR feature), ACLs, journal, extents, htree, 64-bit,
checksums, quota, resize, fallocate, FIEMAP or FS_IOC flags; 32-bit VFS sizes.

Plan: merge ext2/ext3/ext4 into one feature-gated driver with Linux behavior:

1. **Ext2 parity**: full ext2 feature matrix (filetype, sparse_super, large
   file, dir_nlink, extra_isize, resize_inode read, dir_index read); all
   inode/dir/file operations, fast/slow symlinks, holes, inode flags and
   xattr/ACL blocks; 32-bit and 64-bit file offsets; proper `statfs`, label/
   UUID from superblock for `blkid`; refuse unknown incompatible features.
2. **Ext3/journaling**: parse ext3 superblock and JBD2 journal; mount/replay
   journal (descriptor, data, revoke, commit blocks, sequence/checksum,
   wrap-around), transaction commit/checkpoint, revoke records, recovery on
   unclean shutdown, orphan list; `data=ordered|writeback|journal`, `commit=`,
   `barrier`, `errors=`, `acl`, `user_xattr`; `fsync`/`sync` flush ordering;
   e2fsck clean after simulated power loss.
3. **Ext4 features**: extent trees (inode flags, depth, extents, uninitialized
   extents, split/merge), 48-bit block numbers, flex_bg, uninit_bg/block
   group checksums, metadata_csum (crc32c) and journal checksums, huge_file,
   dir_nlink, extra_isize, dir_index (htree read/write), inline_data,
   ea_inode, bigalloc, mmp, casefold/encrypt later; 64-bit inode/file sizes;
   `fallocate` (KEEP_SIZE/PUNCH_HOLE/ZERO_RANGE), `FIEMAP`, trim/discard,
   quotas (user/group/project) where enabled; feature gating so unknown
   features are refused rather than corrupted.
4. **UAPI**: mount by `ext2`/`ext3`/`ext4` (possibly one driver with aliases),
   all Linux mount options above, `statfs` EXT2/EXT3/EXT4 magic, `FS_IOC_GETFLAGS`/
   `FS_IOC_SETFLAGS`, `FS_IOC_GETVERSION`/`SETVERSION`, `FS_IOC_FIEMAP`,
   `FS_IOC_FSGETXATTR`/`FSETXATTR`, `FITRIM`, extended attributes
   (`user.*`, `trusted.*`, `security.*`, `system.posix_acl_*`), POSIX ACLs,
   quotas, `syncfs`/`fsync`/`fdatasync` semantics, inode flags (immutable/
   append enforced by VFS), `stat` fields (nlink/rdev/blocks/blksize),
   `blkid` labels/UUIDs, `e2fsck`/`tune2fs`/`debugfs`/`resize2fs`-compatible
   layout.  Keep root filesystem migration/backward compatibility.
5. **Implementation layering**: buffer head/cache layer with writeback, journal
   layer (jbd2-compatible), extent/indirect block mapper, allocator/group
   descriptors, inode/dir/xattr/ACL, file operations.  Write-ahead commit and
   recovery must be tested before enabling rb/writeback; start read-only
   mount for new features, then read-write behind feature flags.
6. **Tests**: host-generated images with `mke2fs -t ext2 -t ext3 -t ext4`
   (various block sizes, features), `e2fsck -f` before/after every QEMU
   session, `tune2fs`/`debugfs`/`blkid`/`dumpe2fs`; crash/recovery by
   killing QEMU in the middle of writes; large files/sparse files, xattr/ACL,
   flags/immutable, FIEMAP, fallocate, quotas, htree directories, extent
   splits; negative unknown-feature refusal.

### 5.4 ISO9660 (Linux isofs UAPI)

Current: read-only PVD, 512-2048 block sizes, multi-block directories,
extended-attribute record skip, name normalization, multi-block file reads;
no Joliet, Rock Ridge/SUSP, multi-extent files, El Torito, zisofs, symlinks,
device nodes, permissions/timestamps from RR, ISO level 3 long names, mount
options, or 64-bit sizes.  Buffer cache assumes 2048 logical sectors.

Plan:

- Read full volume-descriptor set: primary, supplementary (Joliet UCS-2),
  boot record, volume descriptor terminator; choose PVD/Joliet by mount option
  and validate block sizes 512/1024/2048/4096; multi-session/session option
  where present.
- Rock Ridge/SUSP: `SP`, `ER`, `RR`, `NM`, `PX`, `PN`, `SL`, `TF`, `CL`, `PL`,
  `RE`, `CE` continuations, `ZF` (zisofs optional); map long names, symlinks,
  device numbers, POSIX modes/uid/gid/timestamps, hard links (CL/PL) and
  relocated directories; validate all record lengths/bounds.
- Multi-extent files (continuation flag), 64-bit file sizes, interleaved
  files where applicable, El Torito boot catalog (for boot media UAPI/probe),
  zisofs decompression (optional phase).
- UAPI: `mount -t iso9660` with `norock`, `nojoliet`, `rock`, `map=normal|off|
  acorn`, `uid=`, `gid=`, `umask=`, `iocharset=`, `utf8=`, `check=strict|
  relaxed`, `blocksize=`, `unhide`, `showassoc`, `session=`; `statfs` ISOFS
  magic; stat inode/label/UUID? (ISO volume ID for `blkid`); read-only errors
  (`EROFS`, `ENOENT`, `EINVAL`), no symlink creation.
- Tests: `genisoimage`/`xorriso` images with `-J -R -r -joliet-long`,
  `-iso-level 3`, multi-extent >4 GiB, symlinks/hardlinks/device entries,
  deep directories, El Torito; boot QEMU with ISO as CD; verify names, modes,
  timestamps, large file reads and `isoinfo`/`blkid`.

### 5.5 Other filesystems

- `bootfs`/`bootvol`: Scepter-private boot filesystem.  Keep it out of Linux
  filesystem UAPI; do not reuse Linux magic; document clearly.  Ensure its
  mount/probe cannot be confused with vfat/ext/minix/iso.
- `tmpfs`: Linux-like in-memory filesystem.  Audit for parity: mount options
  `size=`, `nr_inodes=`, `mode=`, `uid=`, `gid=`, `mpol`; `statfs` TMPFS magic;
  no xattr/ACL currently; sparse/hole semantics, `fallocate`, `syncfs`,
  `tmpfs` node fsid/inode numbers.  These are lower priority than the four
  disk filesystems but required before claiming full UAPI parity.
- `devfs`, `procfs`, `sysfs`: pseudo filesystems; UAPI is covered by this
  plan and the two companion plans.
- Not planned: ext4 encryption/casefold in initial scope; NFS/CIFS/FUSE/
  overlayfs/xfs/btrfs/exFAT-specific plugins; UDF; quotaless legacy.

## 6. Phased execution order

Dependencies are listed per phase; each phase ends with focused QEMU tests,
documentation update (`drivers.md`, `storage.md`, `linux-cap.md`,
`syscall-plan.md`, this plan), image validation, commit and push.

| Phase | Work | Depends | Exit criteria |
| --- | --- | --- | --- |
| P0 | UAPI foundation: Linux headers/constants, private ioctl removal, dev_t registry, errno/copy helpers, ioctl structure tests | - | no private ioctl on public paths; golden UAPI compile/test; `/dev` numbering matches Linux |
| P1 | Device model + sysfs core + uevent + procfs core (see companion plans) | P0 | kobject/device/bus/class enumerate; `/sys` mount; uevents; procfs dynamic tree |
| P2 | Block layer parity: gendisk, minors, block ioctls, sysfs block, procfs partitions/diskstats, BLKRRPART/BLKPG, flush/discard | P0,P1 | Linux tools `fdisk`/`blkid`/`dd`/`partprobe` work on IDE; node numbering exact |
| P3 | IDE/ATA + ATAPI CD UAPI; floppy `FD*`; AHCI/SCSI/SG_IO; partition edge cases | P2 | `hdparm`/`eject`/`cdrom` probes, `SG_IO`, floppy media change; QEMU tests |
| P4 | Minix v1/v2/v3, FAT/exFAT, ext2/3/4, ISO9660 (sections 5.1-5.4) | P2, VFS metadata/mount options | images pass host `fsck`; Linux tools work; crash/recovery tests |
| P5 | Input core/evdev/mousedev; TTY/console/VT/PTY/devpts; fbdev; serial; RTC; random/misc/kmsg/pcspk; ACPI classes | P1 | each driver's Linux UAPI test matrix passes; no private nodes/ioctls |
| P6 | Network netdev UAPI: RTL8139 ethtool/MII/sysfs stats; `/proc/net` | P1 | `ifconfig`/`ip`/`ethtool`/`mii-tool` and sysfs/procfs match Linux |
| P7 | PCIe: MCFG/ECAM, bridge/topology, 64-bit BAR, PCIe caps, MSI-X, hotplug/AER, PCI sysfs/procfs | P1,P2 | Q35 root port enumeration, config space, MSI-X, hotplug; `lspci` |
| P8 | USB core + UHCI + OHCI + EHCI; hub, HID, mass storage, usbfs; USB sysfs | P7 (MSI-X optional), P5 input, P3 SCSI | QEMU each HCD; enumeration; evdev HID; block on USB storage; usbfs; hotplug |
| P9 | Full parity sweep, ABI conformance, fuzzing/negative tests, docs | all | every implemented driver has a signed-off UAPI matrix and test |

Rationale: device model/sysfs/procfs/proc plan is prerequisite for all modern
Linux tooling; block/filesystem work is isolated and can proceed in parallel
with input/TTY after P2; PCIe is required before USB on `q35` but USB UHCI/
OHCI/EHCI can start on conventional PCI (`piix3-usb-uhci`, `pci-ohci`,
`usb-ehci`) while PCIe lands.

## 7. Explicit compatibility decisions

- **Baseline**: Linux 2.6.32 i386 UAPI is mandatory.  The following common
  post-2.6.32 pieces are adopted because shipped 2.6.32-era and modern tools
  use them or because they are already implemented: `evdev` EVIOC additions
  (up to `EVIOCREVOKE`/`EVIOCGMASK` in 3.4), `FAT_IOCTL_GET_VOLUME_LABEL`
  (3.7), `FS_IOC_GETFSMAP`/`FITRIM` (2.6.36+), ext4 metadata_csum/inline_data
  (3.5+), exFAT (mainline 5.4+, backported concept), PCIe ECAM/MSI-X (2.6.32
  era), RTC `RTC_VL_*` (3.5+), `TIOCGPTPEER` (4.13) only as optional.  Each
  extension is listed in the implementation parity matrix when added.
- **No pretending**: if a Linux ioctl is not supported by the chosen subset
  of hardware/feature, return Linux's documented error (`-ENOTTY` for unknown
  device ioctl, `-EOPNOTSUPP` for known-but-unsupported ethtool/etc, `-EROFS`,
  `-ENXIO`, `-ENOMEDIUM`) and do not return success without doing the work.
- **No new private UAPI**: Scepter-specific diagnostics must live under
  non-Linux paths/sysfs private attributes, never collide with Linux numbers;
  old private nodes (`/dev/pit0`, `/dev/vga0`, `/dev/pcspk`, `/dev/kbd0`,
  `/dev/input0`, `/dev/mouse`, `/dev/serial*`) are removed from the public
  contract after migration.
- **Security**: raw device ioctls, PCI config/resource, `/dev/mem` (if added),
  `SG_IO`, `RTC_SET_TIME` etc require the same capability checks as Linux
  (CAP_SYS_ADMIN, CAP_SYS_RAWIO, CAP_SYS_TIME, CAP_MKNOD, owning uid/gid); no
  path bypasses `copy_to/from_user` validation.

## 8. Verification and tooling matrix

Every driver test must run under QEMU in the normal image build, with
`tools/validate_image.sh` and serial-harness regression.  Suggested QEMU
devices:

| Area | QEMU invocation |
| --- | --- |
| PCI/PCIe | `-machine q35 -device pcie-root-port`; `-machine pc`; `lspci`, `/sys/bus/pci` |
| IDE | default `-drive if=ide`; `hdparm`, `fdisk`, `blkid`, `dd` |
| AHCI/SATA | `-device ich9-ahci` + SATA disk; `lspci`, `/sys/block/sd*`, `smartctl` |
| Floppy | `-fda image`, `-fdb image`; `dd`, floppy ioctl probe, monitor media change |
| USB UHCI/OHCI/EHCI | `-device piix3-usb-uhci`, `-device usb-ehci`, `-device pci-ohci`; `-device usb-kbd`, `usb-mouse`, `usb-tablet`, `usb-hub`, `usb-storage` |
| Network | `-netdev user,id=n0 -device rtl8139,netdev=n0`; `ifconfig`, `ip`, `ethtool`, `/sys/class/net` |
| Video/input | default VGA; `-device usb-kbd`/`usb-mouse`; fbdev/evdev test programs |
| ACPI/power | QEMU default ACPI; `-machine q35`; battery/AC only if test harness provides them; `/sys/class/power_supply`, `/sys/class/thermal` |
| Filesystems | generated ext2/ext3/ext4/minix/vfat/exfat/iso images as additional `-drive` devices; host `e2fsck`/`fsck.*` verification |

Regression suites:

1. **ABI conformance**: compile-time numeric checks of all implemented ioctl
   numbers/structures against `third_party/linux-uapi`; runtime invalid-pointer
   and wrong-size cases.
2. **Feature tests**: one C/Python serial harness per driver plus existing
   BusyBox/coreutils/third-party tools (`lspci`, `lsusb`, `ip`, `ethtool`,
   `eject`, `hwclock`, `stty`, `setfont`, `showkey`, `setleds`, `evtest`
   equivalent, `fdisk`, `partprobe`, `e2fsck`, `fsck.minix`, `fsck.vfat`,
   `fsck.exfat`, `blkid`, `tune2fs`, `debugfs`).
3. **Negative/corruption tests**: bad pointers, permission denials, missing
   media, disconnect during I/O, malformed on-disk structures, unknown
   features; ensure errors and no kernel panics/UAFs.
4. **Hotplug/lifecycle**: PCIe/USB/pccard-like add/remove and rescan via QEMU
   monitor; media change; driver bind/unbind through sysfs.
5. **Recovery**: ext3/ext4 crash mount replay, FAT/exFAT dirty state, removable
   device reinsert, ACPI S1/S5 transitions.

## 9. Immediate next steps

1. Freeze this audit into `driver-plan.md`, `procfs-plan.md`, `sysfs-plan.md`
   and link them from `drivers.md`/README.
2. Implement P0 (UAPI constants/headers, dev_t/major/minor registry, private
   ioctl removal, errno/copy helpers); re-run existing tests.
3. Implement P1 (device model + sysfs core + procfs seq/dynamic tree) because
   every later UAPI deliverable depends on it.
4. Implement P2/P3 block, IDE, AHCI, floppy UAPI and the common SCSI/SG_IO
   layer; then start filesystem P4 in parallel.
5. Implement input/TTY/console/serial/RTC/random/ACPI UAPI (P5), network (P6),
   PCIe (P7), USB (P8), followed by the full parity sweep (P9).

Work is complete only when a per-driver checklist in this document has every
mandatory item checked, the corresponding QEMU tests are in the tree, and the
driver's Linux tools run unchanged.  The present document deliberately records
the gaps above; no item should be marked done solely because a Scepter-private
approximation exists.
