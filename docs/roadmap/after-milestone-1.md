# After Milestone 1: correctness first

## 5. After Milestone 1: correctness first

These phases are not prerequisites for the musl milestone, but the order below is
the roadmap after it.

### 5.1 Correctness foundation (highest priority)

- Make the buddy allocator use all usable low RAM below the direct-map ceiling;
  decide whether PAE/highmem is required. Add a DMA zone and ISA bounce-buffer
  pool before ISA DMA drivers.
- Define a clock/timer abstraction: PIT fallback, calibrated TSC/LAPIC/HPET when
  present, monotonic/realtime clocks and correct sleep/nanosleep accounting.
- Add the resource layer: PCI resource tracking, PIRQ/ACPI `_PRT`, ISA IRQ/DMA
  allocation, PCI INTx/MSI routing, and no per-driver hard-coded IRQ/port
  assumptions.
- Finish the remaining kernel write-to-user COW paths made necessary by the
  memory audit. The 486 `CR0.WP` write-protection concern applies only to the
  rejected 386 tier; the software COW behavior still has to be correct on every
  supported CPU.

### 5.2 Storage, install media and real VBE

- Add ATA DMA and LBA48; add ATAPI CD-ROM, floppy and USB UHCI/OHCI mass storage.
- Add kernel FAT32 and ISO9660, root discovery by UUID/label, and initramfs
  consumption as appropriate.
- Add El Torito/floppy/USB boot media and real VBE mode setting/fallback paths.
- Provide read-only rescue/install media and an installer that can create an
  ext2 root.

### 5.3 POSIX sockets and networking

- Add the socket object model and Linux i386 socket ABI, including `poll`/`select`,
  nonblocking behavior and `SIGPIPE`.
- Add IPv4, UDP, TCP, DHCP client, DNS resolver and AF_UNIX IPC.
- Add common period NIC drivers (NE2000, 3c90x, Intel e1000) behind a common NIC
  interface. RTL8139 remains the first driver.
- Prefer porting lwIP for TCP/IP, DHCP and DNS rather than extending the current
  raw-frame syscalls; the socket ABI still lives in the kernel.

### 5.4 Threads, futex and concurrency

- Extend the process model to thread groups; implement `clone`, futexes,
  per-thread TLS and signal state, thread-directed signals, robust futex lists
  and correct `exit`/`exit_group`.
- Port pthreads. Only after uniprocessor threading is correct, add SMP: locking,
  per-CPU data, IPIs and reworking the "interrupts disabled while blocking"
  assumptions.

### 5.5 Hardware breadth and power

- Real VBE fallback paths and display validation beyond QEMU.
- USB UHCI/OHCI + HID for keyboard/mouse, serial mouse, CardBus/PCMCIA where
  worthwhile.
- APM power-off/reboot fallback alongside ACPI; battery/thermal interfaces later.
- Audio after storage/network/input: SB16/AdLib and AC'97 with an OSS-compatible
  device interface.
- PAE only if the memory requirement justifies it; it affects page tables, DMA
  masks, kernel direct maps and the user ABI.

### 5.6 Conformance and real software

Do not claim POSIX conformance from the bundled utilities alone. Use musl
libc-test, an Open POSIX Test Suite subset, LTP for Linux-ABI behavior, and real
POSIX programs as integration tests. Optional external shells or BusyBox/dash
may be used as test clients, but they are not the planned replacement for the
current `init`/coreutils.
