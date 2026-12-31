# ACPI and power

`driver/acpi/` implements ACPI table discovery, AML namespace evaluation and
the power/laptop interfaces: sleep states, reset/shutdown, the power and sleep
buttons, GPE/EC event handling, batteries, AC adapters, thermal zones and fans,
plus an APM compatibility device. The subsystem works on ACPI 1.0 machines and
on ACPI 2.0+ machines that publish a 64-bit XSDT and extended FADT.

## 10.1 RSDP and table discovery

The RSDP is searched in the EBDA (`0x40E` segment, first 1 KiB) and then in
the BIOS ROM area (`0xE0000-0xFFFFF`), 16-byte aligned. Both RSDP revisions
are accepted:

- revision 0 (ACPI 1.0): 20-byte RSDP, RSDT of 32-bit physical entries;
- revision 2 (ACPI 2.0+): 36-byte extended RSDP with a 64-bit XSDT address and
  the extended checksum over the full declared length.

A revision-2 RSDP is preferred when both are present. If a revision-2 RSDP
fails its extended checksum, the legacy fields are used only if the first
20-byte checksum is valid (and the 32-bit RSDT path is used).

`acpi_tables_load()` uses the XSDT (`uint64_t` entries) when the RSDP is
revision 2 and the XSDT signature/checksum are valid; otherwise it falls back
to the RSDT (`uint32_t` entries). Every referenced table is mapped, its
signature/length validated and its full checksum verified before it is added
to the table registry (`acpi_table_count()`, `acpi_table_get()`,
`acpi_table_by_sig()`, `acpi_find_table_phys()`). The registry is available at
`/proc/acpi` and to other kernel code (the HPET clocksource looks up `HPET`
through it). `acpi_find_table_phys()` returns a 64-bit physical address.

The current 32-bit kernel maps tables through `ioremap(uintptr_t, size)`, so
tables whose physical address is at or above 4 GiB are reported and skipped;
all tables at addresses below 4 GiB (the normal case, even with an XSDT) are
supported. The XSDT parser itself carries 64-bit entries.

FADT parsing (`acpi_parse_fadt()`) reads the complete ACPI 6.x layout:
legacy 32-bit PM blocks, the 64-bit `X_FIRMWARE_CTRL`/`X_DSDT` fields and the
12-byte `X_PM1a/b_EVT`, `X_PM1a/b_CNT`, `X_PM2_CNT`, `X_PM_TMR`, `X_GPE0/1`
Generic Address Structures (the extended address is preferred when non-zero).
It also records the reset register/value, SCI IRQ, GPE base/lengths, the
`SMI_CMD`/`ACPI_ENABLE` handshake and the FADT flags (power/sleep button,
reset register, hardware-reduced ACPI, ...). FADT 5.0+ sleep-control/status
GAS registers are parsed when the table is long enough.

MADT (`APIC`) parsing lists local APIC/x2APIC processors, I/O APICs, interrupt
source overrides, local APIC NMI sources and local APIC address overrides.
The existing interrupt controller (APIC or legacy PIC fallback) still consumes
the MADT through `g_madt`.

## 10.2 AML namespace and DSDT/SSDT evaluation

`driver/acpi/aml.c` is a small AML interpreter. At boot it maps and parses the
DSDT (from FADT `X_DSDT`/`DSDT`) and every `SSDT` from the table registry in
one pass, registering named objects into a flat namespace (paths are stored
with four-character AML name segments, e.g. `\_SB_.BAT0`). Supported namespace
constructs include `Scope`, `Device`, `Processor`, `PowerResource`,
`ThermalZone`, `OperationRegion`, `Field`, `Method`, `Name`, `Alias`,
`Package`/`VarPackage`, `Buffer`, strings and integers. Top-level `If`/`Else`
blocks are skipped during namespace collection (objects defined only inside
conditional blocks of some DSDTs may therefore be missing).

Evaluation covers the common AML opcodes used by firmware methods: local/arg
registers, `Store`, `Add/Subtract/Multiply/Divide/Mod`, shifts, logic and
comparisons, `If`/`Else`/`While`/`Return`, `Index`/`DerefOf`/`SizeOf`,
`RefOf`, `Concatenate`, `Mid`, conversions, `EISAID` constants, `Revision`,
`Sleep`/`Stall` (no-ops), `Acquire`/`Release` (no-ops) and method invocation.
OperationRegion fields are read/written through the region: `SystemMemory`,
`SystemIO` and `EmbeddedControl` (EC command/data ports `0x62`/`0x66` with the
standard IBF/OBF handshake). `IndexField`/`BankField` bodies are skipped.
`_OSI("Linux")` returns true and other `_OSI` strings return false.

This is enough to evaluate sleep packages (`_S1`/`_S3`/`_S4`/`_S5`), device
`_STA`/`_HID`/`_CID`, thermal (`_TMP`, `_CRT`, `_PSV`, `_HOT`), battery
(`_BIF`/`_BIX`, `_BST`), AC adapter (`_PSR`) and fan (`_FAN`, `_FST`)
methods, which are how the power devices below are discovered.

## 10.3 Sleep, shutdown, reset and buttons

`acpi_shutdown()` writes the S5 value from the evaluated `\_S5` package
(`SLP_TYPa` in bits 10-12 plus `SLP_EN`) to PM1a, and to PM1b when present;
if `_S5` cannot be evaluated the legacy value 0 is used. `acpi_sleep(state)`
supports S1 (the `\_S1` package, then `hlt`) and S5 in the same way. S3 and S4
are reported as unsupported (`-ENOSYS`): the kernel does not yet install a
real-mode wake/resume trampoline, so entering them would lose the machine.
The `/proc/acpi` listing shows each `_Sx` package's `SLP_TYP` values.

Before entering a sleep state the driver sets `SCI_EN` through
`SMI_CMD`/`ACPI_ENABLE` when needed, and programs the PM1 enable register
(power button, sleep button, RTC) and the GPE0/GPE1 enables. `acpi_tick()`
is called from the scheduler timer tick (100 Hz): it polls the PM1 status
every 50 ms (so button events still work when the SCI IRQ is not routed), and
refreshes the battery/AC/thermal/fan values every ~5 s. A pending power button
event is logged, queued for APM and performs a clean S5 poweroff (there is no
userspace power daemon); the sleep button is logged and queued.

GPE status registers are read and cleared (write-1-to-clear) and `_Lxx`
methods are evaluated on the matching GPE number. The SCI IRQ from the FADT
is registered as `acpi-sci` when it is below 16. The Embedded Controller query
byte (`0x84`) can be read from the EC; EC event handling is basic.

`acpi_reboot()` first uses the FADT reset register when
`ACPI_FADT_RESET_REG_SUP` is set (SystemIO or SystemMemory), then falls back
to the PCI reset port `0xCF9`, the keyboard-controller reset port (`0x64`),
and finally a triple fault. The reboot syscall uses this helper.

## 10.4 Procfs, APM and power devices

Procfs exposes two files:

- `/proc/acpi` — ACPI status, root table path (XSDT/RSDT), FADT addresses and
  flags, PM1/GPE blocks, ACPI mode, reset register, EC presence, the `_Sx`
  sleep types, the validated table list (signature, physical address, length,
  revision, checksum), batteries, AC adapters, thermal zones and fans.
- `/proc/acpi_sleep` — write `s1`, `s3`, `s4`, `s5` (also `standby`,
  `suspend`, `poweroff`) to enter that state; read returns usage help.

There is no full APM BIOS implementation (no real-mode INT 15h calls):
`/dev/apm_bios` is an APM 1.2-compatible character device backed by ACPI.
`APM_IOC_STANDBY` enters S1, `APM_IOC_SUSPEND` requests S3 (reported
unsupported for now), `APM_IOC_GETINFO` returns a 20-byte `struct
apm_bios_info` with version `0x0102`. `read()` returns queued power events
(`0x01` power button, `0x02` sleep button, `0x10`/`0x11` AC connected/
disconnected, `0x12`/`0x13` battery low/high).

Device discovery walks the AML namespace:

- `ThermalZone` nodes (`_TMP`/`_CRT`/`_PSV`/`_HOT`) — up to 8 zones; values
  are shown in degrees Celsius (`0.1 K` ACPI units converted).
- `Device` with `_HID`/`_CID` `PNP0C0A` — batteries (`_BIF` or `_BIX` for
  static info, `_BST` for state/rate/remaining/voltage, up to 4).
- `Device` with `_HID`/`_CID` `ACPI0003` — AC adapters (`_PSR`, up to 4).
- `Device` with `_HID`/`_CID` `PNP0C0B` — fans (`_FAN`, `_FST`, up to 8).
- `PNP0C0C`/`PNP0C0E` power/sleep button devices and `PNP0C09` EC devices are
  logged.

`_STA` bit 0 determines whether a device is present. `_BST` state bits follow
ACPI: bit 0 discharging, bit 1 charging, bit 2 critical. `_BIF` power unit 0
means mW/mWh, 1 means mA/mAh.

### Known limits

- S3/S4 suspend and hibernate are not implemented (no resume trampoline).
- ACPI tables above 4 GiB cannot be mapped by the 32-bit `ioremap`.
- The AML interpreter is a subset; `IndexField`/`BankField` and conditional
  top-level definitions are skipped, and complex firmware methods may fail.
- The Embedded Controller transport and GPE method dispatch are implemented
  but QEMU (pc/q35) exposes no EC, so they are not exercised there.
- APM is an ACPI-backed compatibility layer, not a BIOS INT 15h APM driver.
