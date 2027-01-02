# Sysfs UAPI plan

**Status:** planning document (2027-01-02).  Companion to
[driver-plan.md](driver-plan.md) and [procfs-plan.md](procfs-plan.md).  Scepter
currently has a core static sysfs tree (CPU/class/net/TTY/mem/kernel/module/
block/dev plus debugfs, tracefs and securityfs mounts), but no full
kobject/device model; this document defines the complete implementation plan
and Linux contract to target.

**Implementation note:** the initial sysfs/debugfs/tracefs/securityfs trees
were added with the admin/security pass; driver registration, hotplug uevents
and the full object model remain targets of this plan.

## 1. Scope and definition of done

Implement a Linux-compatible `sysfs` filesystem mounted at `/sys` and the
kernel object model behind it.  Linux userspace must be able to use the same
paths, symlink targets, attribute names, file formats, permissions and uevent
protocol it uses on Linux for every driver Scepter ships.

Scope for the first complete milestone (Linux 2.6.32 sysfs ABI plus the
attributes required by the drivers in [driver-plan.md](driver-plan.md)):

- `/sys/devices`: PCI/PCIe, platform and virtual device topology.
- `/sys/bus/{pci,pci_express,usb,platform,serio,scsi}/...` (plus `hid` if a HID bus is exposed).
- `/sys/class/{block,net,tty,graphics,input,misc,mem,rtc,power_supply,
  thermal,hwmon,vtconsole}/...`.
- `/sys/dev/{block,char}/M:m` symlinks, `/sys/block/<disk>` aliases and
  partition directories.
- `/sys/module`, `/sys/firmware`, `/sys/power`, `/sys/kernel` entries that
  common tools/consumers require.
- `/sys/devices/system/{cpu,clocksource,clockevents,memory,node}`.

Non-goals: `sysfs` backing for unsupported subsystems (sound, DRM, wireless,
Bluetooth, USB 3.0/xHCI, NUMA topology beyond one node), debugfs/tracefs
content, securityfs, configfs, full `udev` rules evaluation, `sysfs` mount
namespaces (Linux sysfs is global), and arbitrary user-created files.

Definition of done:

1. `mount -t sysfs sysfs /sys` works (and the same filesystem is available
   for the initramfs before pivot).
2. Every shipped driver registers through the device model and gets the
   Linux sysfs path, symlinks, attributes and uevent.
3. Attribute reads/writes have Linux formats, units, newline rules, modes,
   ownership and error codes; binary attributes (`config`, `resourceN`,
   `uevent`) honor exact read/write rules.
4. `mdev`/udev-style `uevent` processing can create `/dev` nodes by reading
   `DEVNAME`/`MAJOR`/`MINOR`, and `cat /sys/.../uevent` shows Linux env keys.
5. Hotplug/remove/rescan updates the tree atomically and never leaves stale
   entries or dangling references.
6. BusyBox/Linux tools that consume sysfs (`lspci`, `lsusb`, `ip`, `ifconfig`,
   `ethtool`, `hwclock`, `ps`/proc users, `mdev`, input/hwmon test readers)
   work with no bus-specific workaround.

## 2. Current state audit

- No `sysfs` filesystem type, no `/sys` mount, no `kobject`, `kset`,
  `subsystem`, `attribute`, `device`, `bus_type`, `device_driver` or `class`
  core.  `fs/sysfs.c` does not exist.
- Drivers call `devfs_register_device()` directly and independently register
  char/block operations; there is no parent device, bus, driver binding or
  lifetime reference.  `driver/char/char.c` uses a linked list keyed by
  `prim_id`; `driver/block/block.c` uses another list; PCI devices are stored
  in a separate `g_pci_devices[]` array; ACPI power data is exported as custom
  text through `/proc/acpi`.
- No `/sys/devices`, `/sys/bus`, `/sys/class`, `/sys/block`, `/sys/dev`,
  `/sys/module`, `/sys/firmware`, `/sys/power`, `/sys/kernel`.
- No uevent/netlink hotplug path: `NETLINK_KOBJECT_UEVENT` and
  `/proc/sys/kernel/hotplug` are absent; `mdev`/udev cannot run.
- No devtmpfs/device-node lifecycle; devfs nodes are static registrations and
  the current major/minor numbers are Scepter-private (see driver-plan §2.1).
- No automatic driver probe/unbind/remove, no module modalias flow (kmods
  exist but have no bus/device autoloading), no PM callbacks, no sysfs
  `config`/`resource` files for PCI, no per-class attributes for RTC, input,
  fbdev, netdev, TTY, block or ACPI power supplies.

Because there is no sysfs at all, every item in section 4 is a gap; the audit
is the driver inventory in [driver-plan.md](driver-plan.md) and the
class/path matrix below.

## 3. Core architecture

### 3.1 Objects and filesystem model

Implement the Linux object model in a staged, minimal form:

- `kobject`: name, parent, kset/subsystem, ktype, reference count, list of
  attributes, release callback; lifecycle ordering of `kobject_init`,
  `kobject_add`, `kobject_del`, `kobject_put`.
- `kset` and `subsystem`: grouping for `/sys/bus/*`, `/sys/class/*`,
  `/sys/devices/*`, `/sys/module`; each supplies uevent operations and
  attribute groups.
- `attribute` / `attribute_group`: name, mode, `show`, `store`; binary
  attributes with `read`/`write`/`mmap` callbacks and explicit size; attribute
  visibility filtering if needed for optional hardware.  Store receives a
  bounded PAGE_SIZE buffer; `show` writes at most PAGE_SIZE and returns the
  length (Linux convention, newline required for text attributes).  `store`
  returns the consumed user count or negative errno; reject oversized writes
  with `-EINVAL` unless the contract says otherwise.
- `struct device`: parent, bus, class, driver, release, dev_t, name, kobject,
  dma_mask, platform/ACPI/PCI/USB private data, `uevent` callback; helpers
  `device_add`/`device_del`, `device_create`/`device_destroy`,
  `device_register`/`unregister`, `dev_set_name`, `dev_set_drvdata`/
  `dev_get_drvdata`.
- `bus_type`: name, match, probe, remove, shutdown, suspend/resume, uevent,
  device/driver lists; `driver_register`/`unregister`; `bind`/`unbind` sysfs
  operations; `drivers_probe`, `drivers_autoprobe`, `uevent` bus attributes;
  `modalias` shown for autoloading.
- `class`: name, class devices; `class_create`/`class_destroy`,
  `device_create`/`device_destroy` (or `class_device_create`/`destroy` if
  matching the 2.6.32 ABI is simpler), `dev_t` allocation, entity
  `uevent()` generation, class device links under `/sys/class/<class>/<name>`.
  Support both legacy 2.6.32 class-device paths and modern device-class links
  where their UAPI paths overlap; document the chosen stable layout.
- `dev_t` registry: static ranges for Linux majors plus dynamic allocation;
  `register_chrdev_region`/`alloc_chrdev_region` equivalents, `MKDEV`,
  `MAJOR/MINOR`, `dev_name`; ownership per driver; no collisions (fix the
  current ttyS3/APM char 20 collision in driver-plan).
- Device tree backing:
  - `sysfs_dirent`/`sysfs_inode` tree with name, parent, type
    (dir/file/symlink/binary), mode, uid/gid, attribute pointer, private
    data, inode number and children list.
  - `sysfs_create_file`, `sysfs_create_bin_file`, `sysfs_create_link`,
    `sysfs_remove_*`; `sysfs_create_group`/`remove_group`.
  - Symlinks with relative or absolute targets, validated and reference
    counted; `readlink`, `follow_link`; target removal must fail or the linker
    must hold references so no dangling link is observed.
- `sysfs` VFS filesystem:
  - `mount -t sysfs sysfs /sys`; root dentry with inode; superblock ops;
    `stat`/`fstat`, `readdir`, lookup, file read/write, open/release,
    `llseek`, `poll`/`mmap` for attributes that support them, symlink
    `readlink`/`follow_link`.  Attributes are normally non-seekable/one-shot
    per open snapshot; `uevent` and binary config must support the Linux
    rules (`pread`/offset behavior documented per attribute).
  - Modes default 0444 directories; attributes 0444/0644 (or explicit
    owner/group/mode); `sysfs` files are owned by root:root unless a class
    sets otherwise; writes require mode check plus driver/capability policy.
  - Stable inode numbers for the lifetime of the boot; `DT_DIR`, `DT_REG`,
    `DT_LNK`; directory entries include attributes, children and symlinks;
    no `.`/`..` duplication surprises.
  - A write must copy into kernel memory (no raw user pointer), validate
    length/NUL and call `store` in process context with no sysfs locks held
    that could deadlock with driver callbacks.  Removal waits for active
    operations or uses reference counting to prevent UAF.
- `kobject_uevent`:
  - Environment: `ACTION` (`add`/`remove`/`change`/`move`/`online`/`offline`),
    `DEVPATH`, `SUBSYSTEM`, `SEQNUM`, `MAJOR`, `MINOR`, `DEVNAME`, `DRIVER`,
    `MODALIAS` and class-specific variables; NUL-separated key/value pairs
    with trailing NUL, broadcast on `NETLINK_KOBJECT_UEVENT` (protocol 15) to
    userland, optionally invoking `/proc/sys/kernel/hotplug` helper.
  - `uevent` attribute supports read (environment text, one key per line) and
    write (trigger add/change; Linux semantics).
  - Emit on `device_add`, `device_del`, class device add/remove, driver
    bind/unbind where Linux does, media/state changes where documented.
  - `mdev`/udev must be able to create/delete `/dev` nodes from `DEVNAME`/
    `MAJOR`/`MINOR`; devtmpfs may optionally auto-create nodes and emit the
    same events (avoid double-creation conflicts).

### 3.2 Sysfs mount, root layout and namespace rules

Linux sysfs is a global filesystem (not per-netns for `/sys` itself), while
device state may be selected by the caller's namespaces for specific net
attributes.  Implement:

```text
/sys/
  block/                    legacy aliases for block devices
  bus/{pci,pci_express,usb,platform,serio,scsi,hid,...}/
      devices/  drivers/  drivers/<drv>/{bind,unbind,new_id,uevent,module}
      drivers_probe  drivers_autoprobe  uevent  modalias/
  class/{block,net,tty,graphics,input,misc,mem,rtc,power_supply,thermal,hwmon,vtconsole,...}/
  dev/{block,char}/M:m
  devices/
      pci0000:00/...          PCI/PCIe hierarchy, root ports/bridges
      platform/<name>/        i8042, serial8250, pcspkr, ...
      system/{cpu,clocksource,clockevents,memory,node}/...
      virtual/{block,net,tty,graphics,input,misc,...}/...
  firmware/acpi/{tables,dsdt,...}
  kernel/{uevent_helper,...}
  module/<name>/...
  power/{state,disk,wakeup_count,...}
```

Sysfs path names must follow Linux conventions: PCI device directory
`0000:BB:DD.F` under the parent bridge path; `/sys/bus/pci/devices` entries
are symlinks to the device directory; `/sys/class/<class>/<name>` symlinks to
the device; `/sys/dev/{block,char}/M:m` symlink to the device; `/sys/block/*
and /sys/class/block/* are symlinks (no duplicated attributes).  Symlink
targets should be relative where Linux uses relative links; `readlink` must
match the Linux convention closely enough for `udev`/`mdev` and path-walking
tools.

## 4. Target UAPI tree and attribute matrix

The following is the required minimum for the drivers in driver-plan.  Each
row also defines tests; exact Linux formatting/units are part of the contract.

### 4.1 System and firmware

| Path | Attributes / files | Semantics |
| --- | --- | --- |
| `/sys/devices/system/cpu/cpu0` | `online`, `possible`, `present`, `uevent`, `cpu_capacity` (if configured) | single CPU; `online` 1, `possible`/`present` `0` or `0-0` as Linux 2.6.32 (`0`) |
| `/sys/devices/system/cpu/online`, `possible`, `present` | text masks | CPU0 only |
| `/sys/devices/system/clocksource/clocksource0` | `current_clocksource`, `available_clocksource`, `uevent` | selectable PIT/HPET/TSC list; write `current_clocksource` validates/sets or returns error |
| `/sys/devices/system/clockevents/clockevent0` | `name`, `current_device`, `uevent` | scheduler tick device information |
| `/sys/devices/system/memory/memory0` | `state`, `online`, `phys_index`, `block_size_bytes`, `uevent` | memory block 0 |
| `/sys/devices/system/node/node0` | `cpulist`, `meminfo`, `uevent` | single NUMA node |
| `/sys/firmware/acpi/tables` | `DSDT`, `FACP`, `APIC`, `MCFG`, `HPET`, `RSDT`, `XSDT`, ... | binary ACPI table files with exact lengths, read-only |
| `/sys/firmware/acpi/tables/dynamic` | dynamic SSDTs where present | binary |
| `/sys/firmware/memmap/<n>` | `start`, `end`, `type` | E820 memory map, Linux formatting (`usable`, `reserved`, ...) |
| `/sys/power` | `state`, `disk`, `wakeup_count`, `wakeup_count` write, `pm_test`, `autosleep` only if supported | `state` read reflects supported Linux states (`standby mem disk` in the 2.6.32 baseline; `freeze` only if adopted as an extension; S1/S5 supported; S3/S4 errors as Linux), write enters sleep; `disk` reflects `platform`/`shutdown` supported modes |
| `/sys/kernel` | `uevent_helper`, `mm`, `debug` (empty dir), `fscaps` only if implemented | minimal required (`uevent_helper` path, `/sys/kernel/debug` mountpoint) |
| `/sys/module/<name>` | `parameters/*`, `sections/*`, `holders`, `notes`, `uevent`, `initstate`, `coresize`, `initsize`, `refcnt`, `taint` | reflects loaded kmods; parameters with mode and live values; `holders`/`refcnt` truthful |

### 4.2 PCI/PCIe bus and devices

| Path | Attributes | Semantics / requirement |
| --- | --- | --- |
| `/sys/bus/pci/devices/0000:BB:DD.F` | symlink to `/sys/devices/...` | sorted by domain/bus/slot/function; also `0000:00:1f.2` even on non-q35 |
| device dir | `vendor`, `device`, `subsystem_vendor`, `subsystem_device`, `class`, `revision`, `irq`, `local_cpulist`, `modalias`, `driver` symlink, `enable`, `broken_parity_status`, `msi_bus`, `remove`, `rescan`, `uevent` | 4-hex-digit `vendor`/`device`/`subsystem_*`, 6-hex `class`; read-only where Linux is; `driver` symlink to `/sys/bus/pci/drivers/<name>`; `enable` file mode 0644 |
| device dir | `resource`, `resource0..5`, `rom`, `config` | binary; `resource` text rows `start end flags` (64-bit), `resourceN` mmap/read/write for memory BARs, `config` read/write 256/4096-byte config space (permissions/CAP_SYS_ADMIN), `rom` only if ROM BAR enabled |
| `/sys/bus/pci` | `devices`, `drivers`, `drivers_probe`, `drivers_autoprobe`, `uevent`, `rescan`, `resource_alignment` | `rescan` root-writable triggers hotplug scan and uevents; driver autoprobe |
| `/sys/bus/pci/drivers/<driver>` | `bind`, `unbind`, `new_id`, `remove_id`, `uevent`, `module` symlink | writes bind/unbind by BDF; `new_id` dynamic IDs; only where driver supports |
| PCIe-specific | `current_link_speed`, `current_link_width`, `max_link_speed`, `max_link_width`, `secondary_bus_number`, `subordinate_bus_number`, `aer_dev_correctable`, `aer_dev_nonfatal`, `aer_dev_fatal`, `aer_rootport_total_err_*`, `pcie_aspm` | values from PCIe capability registers; expose only for PCIe devices/ports; AER counts/files backed by actual error handling |
| `/sys/class/...` PCI consumers | `class/net/<if>/device`, `class/block/.../device` | links to PCI device paths |

### 4.3 Platform and virtual devices

| Path | Attributes | Required behavior |
| --- | --- | --- |
| `/sys/bus/platform/devices/<name>` | symlinks/attrs | names such as `i8042`, `serial8250`, `pcspkr`, `rtc_cmos`, `acpi`; `driver` symlink |
| `/sys/bus/platform/drivers/<driver>` | `bind`, `unbind`, `uevent` | driver bind/unbind for uart/i8042/etc |
| `/sys/devices/platform/i8042` | `uevent`, child serio dirs | keyboard/mouse controller parent |
| `/sys/devices/platform/i8042/serio0`, `serio1` | `uevent`, input child links | serio devices for keyboard/mouse |
| `/sys/bus/serio/{devices,drivers}` | `serio0`, `serio1`, drivers | i8042 keyboard/mouse bus UAPI |
| `/sys/bus/pci_express/{devices,drivers}` | root-port/PCIe endpoint symlinks, drivers | optional PCIe bus view; primary PCIe attributes remain under `/sys/bus/pci/devices/...` |
| `/sys/devices/platform/serial8250` | `uevent` | serial platform device (or PCI serial parent for PCI UARTs) |
| `/sys/devices/platform/pcspkr` | `uevent`, input link | PC speaker platform/input device |
| `/sys/devices/platform/rtc_cmos` | `uevent` | RTC parent (ACPI/PNP where available) |

### 4.4 Block class and disks

| Path | Attributes / files | Semantics |
| --- | --- | --- |
| `/sys/block/<disk>` | symlink to `/sys/devices/.../block/<disk>` | disk names `hda`, `sda`, `sr0`, `fd0`; also `/sys/class/block/<disk>` |
| disk dir | `dev` (`major:minor`), `size` (512-byte sectors), `ro`, `removable`, `range`, `stat`, `inflight`, `uevent`, `holders`, `slaves`, `capability`, `ext_range`, `alignment_offset`, `discard_alignment` | `size` is 512-byte sectors regardless of logical sector size; `stat` 11 Linux counters; `uevent` `MAJOR/MINOR/DEVNAME` |
| disk dir | `queue/{logical_block_size,physical_block_size,minimum_io_size,optimal_io_size,rotational,nomerges,rq_affinity,scheduler,write_cache,read_ahead_kb,discard_max_bytes,discard_granularity,max_sectors_kb,io_poll,zoned}` | read-only/writable Linux attributes; scheduler only if a scheduler exists (`none`/simple); `write_cache` reports actual flush policy; `rotational` from device/ATA/MMC info |
| disk dir | `device` symlink, `subsystem` symlink, `partition` in partition dir | parent device link (`pci`/`usb` etc.) |
| `/sys/block/<disk>/<part>` | `partition` (#), `start` (sector), `size` (sectors), `dev` (`major:minor`), `ro`, `stat`, `uevent`, `alignment_offset`, `inflight` | partition names `sda1`, `hda1`, `sr0` has no partitions; partition minors follow driver-plan §2.1 |
| `/sys/class/block` | symlinks | all disks and partitions |
| `/sys/dev/block/M:m` | symlink | points to block device dir |

### 4.5 Network class

For `/sys/class/net/{eth0,lo}` and `/sys/devices/virtual/net/...` (or PCI
parent `device` symlink for RTL8139):

- `address` (lowercase colon MAC), `addr_len`, `addr_assign_type`,
  `broadcast`, `carrier`, `carrier_changes`, `dev_id`, `dev_port`, `dormant`,
  `duplex` (`full`/`half`/`unknown`), `flags` (hex), `ifindex`, `iflink`,
  `link_mode`, `mtu`, `name_assign_type`, `netdev_group`, `operstate`
  (`up`/`down`/`unknown`...), `speed` (Mb/s), `tx_queue_len`, `type` (ARPHRD
  type, 1 for Ethernet, 772 loopback), `uevent`, `device` symlink,
  `statistics/{rx_packets,rx_bytes,rx_errors,rx_dropped,rx_over_errors,
  rx_crc_errors,rx_frame_errors,rx_fifo_errors,rx_missed_errors,
  tx_packets,tx_bytes,tx_errors,tx_dropped,tx_aborted_errors,
  tx_carrier_errors,tx_fifo_errors,tx_heartbeat_errors,tx_window_errors,
  rx_compressed,tx_compressed,multicast,collisions}`,
  `queues/{rx-0,tx-0}/{rps_cpus,rps_flow_cnt,xps_cpus,traffic_class,byte_queue_limits/*}`
  only if exposed by the net core; `netdev_group` etc.
- `/sys/devices/virtual/net/lo` parent for loopback; Ethernet device path
  under the PCI device with `device` symlink in the class entry.
- `uevent` includes `INTERFACE=eth0`, `IFINDEX`, `MAJOR/MINOR` only where
  Linux does; `change` uevent on up/down/address/MTU changes where practical.
- `/sys/class/net/<if>/device/driver` links to `rtl8139`/`8139too`; driver
  identity and module alias are in driver-plan §3.6.

### 4.6 TTY, console and VT

| Path | Attributes | Semantics |
| --- | --- | --- |
| `/sys/class/tty/tty0`..`ttyN` | `dev` (`4:minor`), `active`, `uevent`, `subsystem`, `device`/`driver` symlinks | `active` 1 for foreground console on each VT (Linux 2.6.32 has this); `dev` matches tty major/minor |
| `/sys/class/tty/ttyS0`.. | `dev` (`4:64+`), `type` (`0`=serial), `line` (port index), `port` (I/O base hex), `irq`, `uartclk`, `flags`, `uevent`, `device` | serial8250-class attributes; only real UARTs |
| `/sys/class/tty/console` | `dev` (`5:1`), `active`, `uevent` | console device alias |
| `/sys/class/tty/tty` | `dev` (`5:0`), `uevent` | controlling tty alias |
| `/sys/class/tty/ptmx` | `dev` (`5:2`), `uevent` | PTY master |
| `/sys/devices/virtual/vtconsole/vtcon0` | `name`, `bind`, `uevent` | console binding (if framebuffer console implemented) |
| `/sys/devices/virtual/tty/tty0`, ttyS* | parent virtual devices | class entries link here |
| `/sys/class/vtconsole` | symlinks | only if multiple console backends are implemented |

### 4.7 Graphics/fbdev

For `/sys/class/graphics/fb0` and `/sys/devices/.../graphics/fb0`:

- `dev` (`29:0`), `name` (driver name), `virtual_size` (`W,H`), `bits_per_pixel`,
  `stride` (bytes per line), `modes` (mode list `U:WxHp-...`), `mode` (current
  mode), `blank` (FB_BLANK_* value, writable), `pan` (writable y/x pan;
  single-buffer only rejects nonzero with EINVAL as Linux), `rotate`
  (read/write supported values), `uevent`, `subsystem`, `device` symlink.
- `/sys/devices/virtual/graphics/fb0` or framebuffer parent (platform/PCI);
  `/sys/class/graphics/fbcon` (`cursor_blink`, `scroll` only if fbcon UAPI
  implemented; optional).
- `/sys/class/backlight/*` only if backlight hardware exists (not planned for
  VGA/VBE); do not fabricate.

### 4.8 Input class and event devices

Input core (driver-plan §3.8) registers devices and handlers; required sysfs:

- `/sys/class/input/input0/` (physical input device): `name`, `phys`, `uniq`,
  `id/{bustype,vendor,product,version}`, `capabilities/{ev,key,rel,abs,msc,
  led,snd,sw,ff}`, `modalias`, `uevent`, `event0`/`mouse0` child symlinks.
- `/sys/class/input/event0/`: `dev` (`13:64`), `name`, `phys`, `uniq`, `id/*`,
  `capabilities/*`, `modalias`, `uevent`, `device` symlink to inputN.
- `/sys/class/input/mouse0/`: `dev` (`13:32+`), `name`, `uevent`;
  `/sys/class/input/mice/`: `dev` (`13:63`), `name`, `uevent`.
- Parent paths under `/sys/devices/platform/i8042/serio0/input/input0/` with
  `event0` link; `/sys/bus/serio` devices as in 4.3.
- `/sys/class/input/js*` omitted (no joystick driver).

Attribute values reflect evdev capability bitmaps and device identity; a
write to `uevent` triggers `change` (unless device removal).

### 4.9 RTC, misc/mem, APM, ACPI power/thermal/hwmon

- `/sys/class/rtc/rtc0`: `dev` (`254:0`), `name` (`rtc_cmos`), `date`
  (`YYYY-MM-DD`), `time` (`HH:MM:SS`), `since_epoch` (integer seconds),
  `wakealarm` (writable alarm time/epoch per Linux format), `max_user_freq`,
  `hctosys`, `uevent`, `device`/`subsystem` links.
- `/sys/class/mem/{null,zero,full,random,urandom,kmsg}` (and `mem` if
  exposed): `dev` matching Linux major 1/minor 3,5,7,8,9,11, `uevent`;
  `/sys/class/misc/{random,urandom,apm_bios,...}` if Linux uses misc class
  paths (choose and document one canonical path; expose aliases only where
  Linux does).  `/sys/dev/char/1:3` etc.
- `/sys/class/misc/apm_bios`: `dev` (`10:134`), `uevent`; APM ioctl parity in
  driver-plan §3.12.
- ACPI power supply: `/sys/class/power_supply/ACAD` and `BAT0`/`BAT1` with
  Linux `type`, `online`, `status`, `present`, `capacity`, `energy_now`,
  `energy_full`, `energy_full_design`, `power_now`, `voltage_now`,
  `current_now`, `model_name`, `manufacturer`, `serial_number`, `technology`,
  `cycle_count`, `uevent`, `device` symlink; values obtained from AML
  `_STA`/`_BIF`/`_BIX`/`_BST`/`_PSR`.
- Thermal: `/sys/class/thermal/thermal_zoneN/{type,temp,mode,policy,
  trip_point_0_temp,trip_point_0_type,passive,uevent}` (millidegrees C);
  cooling devices/fans as `/sys/class/thermal/cooling_deviceN/{type,max_state,
  cur_state}` and/or `/sys/class/hwmon/hwmonN/{name,fan1_input,...}` matching
  the chosen Linux ACPI fan representation.
- `/sys/class/input/event*` for ACPI power/sleep/lid buttons (`KEY_POWER`,
  `KEY_SLEEP`, `KEY_LID`), and/or `/sys/class/leds` for LEDs only if hardware
  exists.
- ACPI `/sys/firmware/acpi/tables/*` as in 4.1; `/sys/devices/LNXSYSTM:00/...`
  ACPI device tree paths if matching Linux `lspci`/`udev` expectations; at
  minimum expose the device links needed by power_supply/thermal (`device`
  symlink to ACPI device) and document any simplification.

### 4.10 Driver/module and uevent files

- `/sys/module/<name>/`: `parameters/<param>` (mode 0400/0444/0644 as
  declared), `sections/*` (addresses where safe), `holders`, `notes`,
  `uevent`, `initstate`, `coresize`, `initsize`, `refcnt`, `taint`.
- `/sys/bus/<bus>/drivers/<driver>/module` symlink to `/sys/module/<name>`;
  `bind`/`unbind` root-writable; `new_id`/`remove_id` where the bus supports
  dynamic IDs (PCI/USB).
- `/sys/class/<class>/<device>/uevent`: read env text; write triggers
  `change`; for removable devices supports remove/rescan where Linux does.
- `/sys/kernel/uevent_helper` (or `/proc/sys/kernel/hotplug`, support both
  paths if Linux compatibility requires) and `NETLINK_KOBJECT_UEVENT`.
- Module autoload: emit `MODALIAS`/bus `modalias`; optional kmod loader hook
  can be called when a module exists, but UAPI does not require it for P0.

## 5. Attribute and lifecycle rules

1. **Read**: each open reads from current driver state; short read at EOF;
   `read` may be called with small buffers and offsets according to the
   attribute type; text attributes provide one newline and exact Linux fields.
2. **Write**: buffer bounded to one page; validate length, newline and value;
   ignore no errors; update state synchronously and return input length;
   error returns are Linux errno (`-EINVAL`, `-ERANGE`, `-EPERM`, `-EBUSY`,
   `-ENODEV`); side effects (hardware programming, uevent, netdev flags)
   happen while sysfs write lock is not held over blocking I/O.
3. **Permissions**: default root-owned; use Linux mode bits; writes to power/
   PCI config/resource/uevent/bind/unbind check `CAP_SYS_ADMIN` (or
   `CAP_SYS_RAWIO` for raw resources, `CAP_NET_ADMIN` for net attributes).
   User namespace capability checks follow the owning namespace.  No
   world-writable attributes.
4. **Symlinks**: created only for canonical `device`/`driver`/`subsystem`/
   `bus`/`class` relationships and `/sys/dev`; target existence tied to
   object lifetime; avoid absolute paths where Linux uses relative links.
5. **Removal**: `device_del` removes attributes/links before freeing device
   memory; open file descriptors keep a reference to the attribute/device
   and subsequent reads return `-ENODEV`/safe snapshot as Linux; no UAF;
   uevent `remove` emitted before node removal.
6. **Probe/bind**: bus `match` (vendor/device ID, class, ACPI ID, platform
   name, USB VID/PID/class) and `probe`/`remove`; defer until dependents exist
   (e.g. UHCI before HID); bind failures release resources; bind/unbind via
   sysfs invokes the same path.
7. **Concurrency**: sysfs operations run in process context; protect the
   object tree and attribute lists with locks/refcounts; `store`/`show`
   callbacks must not deadlock with removal; serialize overlapping
   bind/unbind and hotplug events.

## 6. Implementation phases

| Phase | Deliverable | Depends | Exit criteria |
| --- | --- | --- | --- |
| S0 | Core kobject/kset/attribute + sysfs VFS tree: dirs, text attrs, read/write, symlinks, mount/stat/readdir/lookup, refcounted removal | driver-plan P0 (dev_t, VFS symlink/stat) | `/sys` mounts; in-kernel test attributes appear, read/write/error tests pass; symlink/stat/readdir correct; concurrent remove/open stress clean |
| S1 | Device model: `device`, `bus_type`, `driver`, `class`, `device_add/del`, dev_t allocation, devtmpfs-style `/dev` nodes, uevent + netlink, `/sys/dev` and `/sys/bus` skeleton, bind/unbind | S0, driver-plan P0/P1 | a dummy bus/device binds/unbinds, emits add/remove uevent, creates `/dev` node via mdev and `/sys` links; no ID collisions |
| S2 | System/platform/virtual trees: CPU, clocksource, clockevents, memory, node, platform (i8042, serial8250, pcspkr, rtc), virtual class parents; `/sys/module`; `/sys/firmware/memmap` and ACPI tables; `/sys/power` | S1, ACPI/timer/input registration | QEMU reads complete system/platform tree; `cat` attrs correct; lseek/readdir/stat work |
| S3 | PCI/PCIe bus: device dirs, resources/config, PCIe caps, drivers, rescan/remove, hotplug uevent; `/sys/bus/pci` and `/sys/dev` links | S1, driver-plan P7 | `lspci`, Q35 root port hotplug; config/resource and symlink matrix pass |
| S4 | Block/class: `/sys/block`, `/sys/class/block`, partitions, queue attrs, `/sys/dev/block`; network class (`/sys/class/net`, statistics, netdev attrs); tty class; graphics/fbdev; RTC; mem/misc | S1, driver-plan P2/P3/P5/P6 | `fdisk`/`blkid`/`ip`/`ethtool`/`hwclock`-style sysfs reads; read/write attrs verified; uevents for add/remove |
| S5 | Input/serio class, HID event class, ACPI power_supply/thermal/hwmon/buttons, USB bus/devices/interfaces, usb-storage/sd class links, usbfs uevent | S1, S4, driver-plan P5/P8 | `/proc/bus/input/devices` agrees; `/sys/class/input` and power/thermal attrs; USB device tree and hotplug; mdev node creation |
| S6 | Module/uevent/bind/unbind parity, ACPI table exports, hotplug/rescan, permissions/ptrace, stress/fuzz, docs/tests | S0-S5 | full sysfs inventory test; no dangling links/UAFs; every driver-plan UAPI row has its sysfs entries and test |

SP0-S1 should land before procfs R4/R5 and before any driver migration that
needs class/bus paths.  S0/S1 can proceed in parallel with storage/filesystem
work (driver-plan P2-P4) once the P0 VFS prerequisites exist.

## 7. Testing plan

- **Tree/ABI tests**: C/serial harness mounts sysfs, checks existence,
  `lstat`/`readlink` targets, `DT_*`, modes and ownership of every required
  path; verifies no duplicate/missing entries; `find /sys` smoke test.
- **Attribute format tests**: one test per driver class: PCI vendor/device/
  class strings; block `dev/size/ro/partition/start/stat`; net MAC/MTU/flags/
  stats; tty dev/type/line; fb modes/stride; rtc date/time/wakealarm; input
  name/id/capabilities; power_supply/thermal sensor values; clocksource lists;
  module fields.  Compare field names/units against Linux references.
- **Write/error tests**: `enable`, `uevent`, `bind`/`unbind`, PCI `remove`/
  `rescan`, block `queue/write_cache`/`scheduler`, net flags/MTU, fb blank/pan,
  RTC wakealarm, input `uevent`, power state; invalid values/lengths/
  permissions/unknown files return Linux errno and do not corrupt state.
- **uevent tests**: open `NETLINK_KOBJECT_UEVENT` socket, trigger device add/
  remove/change (PCI rescan/hotplug, USB disconnect via QEMU monitor, block
  media change, net link), verify key/value ordering, NUL separators,
  `SEQNUM`, `DEVPATH`, `SUBSYSTEM`, `MAJOR/MINOR/DEVNAME`; test `mdev` node
  creation from uevents; `/sys/.../uevent` write.
- **Driver tools**: `lspci` (sysfs or `/proc/bus/pci`), `lsusb`/`usb-devices`,
  `ip`, `ifconfig`, `ethtool`, `mii-tool`, `hwclock`, `eject`, `fdisk`,
  `blkid`, `mdev`, `evtest`-style input reader, `cat /sys/class/...`.
- **Lifecycle/stress**: unbind/rebind, PCI hotplug remove/add, USB attach/
  detach while attributes open, driver removal with open sysfs files, bind/
  unbind loops, mount/unmount sysfs, concurrent reads/writes; verify no
  stale paths or leaked refs.
- **Security**: non-root writes to root-only attrs, `/sys/bus/pci/.../config`
  and `resourceN`, `/sys/power/state`, `/sys/kernel/uevent_helper`; user
  namespace writes; no path traversal/unsafe symlink following; attribute
  buffer bounds.
- **QEMU matrix**: `-machine pc` and `-machine q35`; PCIe root port; IDE and
  AHCI disks; UHCI/OHCI/EHCI USB; rtl8139; VGA/VBE; ACPI battery/AC where
  available; verify tree on each configuration and with device unplug/replug.
- **Regression**: existing image validation, serial shell, namespace/cgroup/
  procfs tests; boot timing/memory footprint bounded; README docs updated.

## 8. Decisions, risks and non-goals

- **Class layout choice**: Linux 2.6.32 still had `class_device` directories
  under `/sys/class/<class>/<name>` and device symlinks under
  `/sys/devices/.../<class>/<name>`.  Expose the canonical
  `/sys/class/<class>/<name>` symlink/device path that udev/mdev expects;
  keep the legacy compat tree only where it does not create conflicting
  paths.  Document the canonical path per class in section 4.
- **No fake attributes**: if a knob is not backed by real state/behavior,
  omit it or return the Linux known-unsupported error; do not expose a
  read-only zero that pretends to work.  Conversely, tools that require a
  sysfs attribute to exist need the real attribute (e.g. `dev`, `uevent`,
  `size`, `address`, `speed`).
- **Kernel size/complexity**: sysfs adds generic object model and class
  registrations; keep attribute strings/data static and avoid heap churn on
  hot paths.  Use per-class generator callbacks for large tables where memory
  is a concern.
- **No sysfs mount namespaces**, no user-created attributes, no configfs,
  no debugfs, no udev database; `mdev`/udev-like userland consumes uevents.
- **Dependencies**: procfs-plan (R0) shares VFS symlink/inode work; driver-plan
  P0/P1 supplies device/class registration and Linux dev_t; PCIe/USB plans
  supply the bus trees and hotplug events.

## 9. Immediate next steps

1. Add S0 sysfs core (`fs/sysfs.c`, kobject/attribute/symlink/VFS) plus an
   in-kernel self-test; mount `/sys` in initramfs initialization.
2. Add S1 device/bus/class core, dev_t allocation and devtmpfs-style `/dev`
   node creation, `kobject_uevent`/netlink; write a dummy platform device
   test showing add/remove/bind/unbind, sysfs links and `mdev` node creation.
3. Register existing drivers in this order: platform (i8042, serial8250,
   pcspkr, rtc_cmos), system (cpu/clocksource/clockevents/memory/node), block
   and partitions, net, tty, fbdev, input/serio, ACPI power/thermal, PCI/PCIe,
   USB.  Keep the current devfs API as a temporary bridge and remove private
   node creation as each class migrates.
4. Add fixture tests for every attribute row in section 4 and wire them into
   the image/QEMU regression; then update `drivers.md`, `linux-cap.md`,
   `syscall-plan.md` and this plan's checklists.
