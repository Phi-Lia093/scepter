# Video, console and input

Detailed reference for the VGA/VBE graphics stack, framebuffer device, TTY/termios,
serial, PS/2 keyboard/mouse and other character devices; referenced from
[drivers.md](drivers.md).

- **VGA text** (`driver/char/vga.c`): 80x25, cursor and scrolling, `/dev/vga0`.
  It is the final fallback when no linear framebuffer is available.
- **VBE** (`driver/video/vbe.c`, `gfxcon.c`): stage 2 attempts VBE INT 10h
  linear modes first; it then tries a VBE/DISPI BIOS sequence. If both fail
  the screen stays in text mode. The kernel consumes a stage-2 framebuffer if
  present, otherwise probes DISPI itself, and finally keeps VGA text. The
  framebuffer console is `/dev/fb0` (char device 14) with Linux framebuffer
  ioctls and `mmap` support (`driver/video/fbdev.c`): FBIOGET/FBIOPUT_VSCREENINFO
  (a differing resolution or depth performs a runtime VBE DISPI mode switch
  via `video_set_mode`), FBIOGET_FSCREENINFO, FBIOPAN_DISPLAY (single-buffer,
  offsets must be 0), FBIOBLANK, FBIOGET_VBLANK, FBIOGET/FBIOPUTCMAP
  (truecolor: -EINVAL) and FBIO_WAITFORVSYNC.
- **Console routing:** `printk` writes to the active display backend (VGA text
  or graphics console) and to serial, and mirrors output into the kernel log
  ring buffer. Once userspace claims the display (`tty_clear`), kernel display
  output stops and serial-only logging remains. `/dev/kmsg` (char 16) exposes
  the ring buffer.
- **TTY / virtual terminals** (`driver/char/tty.c`): 12 virtual terminals
  `tty1`..`tty12` (char 2, devfs minors 0..11) shown on the VGA text or
  graphics console, plus `/dev/tty0` (minor 0xF0) as the active console.
  Each VT owns its screen cells, cursor, ANSI parser, termios line
  discipline (ICANON, ISIG, ECHO/ECHOE/ECHOK/ECHOPRT, ICRNL, OPOST/ONLCR,
  VINTR/VQUIT/VSUSP/VEOF/VERASE/VKILL, VMIN/VTIME raw mode) and foreground
  process group/session.  The VT count is configured on the kernel command
  line with `vts=N` (1..12, default 12).  Ctrl+Alt+F1..F12 captured by the
  keyboard driver switch the visible VT (`tty_switch_vt`); ioctl
  `VT_GETACTIVE`/`VT_SETACTIVE`/`VT_GETCOUNT` (0x5601..) expose the same from
  userland.  POSIX termios ioctls: TCGETS/TCSETS/TCSETSW/TCSETSF, TIOCGWINSZ,
  TIOCSCTTY/TIOCNOTTY, TIOCSPGRP/TIOCGPGRP.  The init process opens
  `/dev/tty1` by default (or `/dev/<console>` when `console=ttyS0` etc. is
  given), so the startup shell runs on tty1.
  ANSI/VT100 output support: cursor movement (CUU/CUD/CUF/CUB/CNL/CPL/CHA/VPA/
  CUP/HVP), erase (ED 0-3, EL 0-2, ECH), insert/delete lines and characters
  (IL/DL/ICH/DCH), scroll up/down (SU/SD), scroll region (DECSTBM, plus
  IND/RI/NEL), save/restore cursor (DECSC/DECRC, CSI s/u), SGR (reset, bold,
  faint, reverse, normal intensity, default colours, 30-37/40-47,
  90-97/100-107), DECTCEM cursor show/hide (`CSI ?25 h/l`), DSR/DA replies
  (`CSI 5n/6n/c`), and RIS reset.  The software cursor on the graphics console
  blinks with a 500 ms half-period from the timer tick; the VGA text hardware
  cursor is toggled via CRTC cursor start/end.
  POSIX termios ioctls also include TCSBRK, TCXONC (IXON ^S/^Q output flow
  control via VSTART/VSTOP), TCFLSH, TIOCINQ/FIONREAD, TIOCOUTQ, TIOCSWINSZ
  (resize + SIGWINCH), TIOCMGET/TIOCMSET/TIOCMBIS/TIOCMBIC (modem lines:
  no-op success), TIOCGSOFTCAR/TIOCSSOFTCAR (CLOCAL), TIOCGSID.
  `driver/char/serial_tty.c` provides one line discipline per detected UART:
  `/dev/ttyS0`..`/dev/ttySN` (char devices 17..), each with its own termios,
  input buffers, session and foreground pgrp; input is polled from the
  scheduler tick (LAPIC timer/HPET/PIT).
- **Serial** (`driver/char/serial.c`): up to four UARTs, PCI UARTs first,
  then legacy COM1-COM4; polled I/O at 115200 8N1 (no UART IRQ), MMIO UARTs
  are skipped. `/dev/serial0`..`/dev/serial3` are char devices 10-13;
  `serial0` is the kernel log output.
- **PS/2 keyboard** (`driver/char/kbd.c`): IRQ1, scan set-1 with E0
  extended-key prefix.  Modifiers: both Shift, Control, Alt, CapsLock (and
  E0 Ctrl/Alt).  Produces ASCII/control bytes for the TTY line discipline and
  ANSI sequences for Up/Down/Left/Right (`ESC[A`..`ESC[D`), Home/End,
  PgUp/PgDn, Insert/Delete; F1-F12 emit xterm sequences; Ctrl+Alt+F1..F12
  switch the active VT.  `/dev/kbd0` (char 3) is the character stream;
  `/dev/input0` (char 18) delivers Linux-style `struct input_event` records
  (EV_KEY make/break, Linux keycodes) for userland input handling.
- **PS/2 mouse** (`driver/char/mouse.c`): IRQ12, packet buffering,
  `/dev/mouse` (char 15).
- **Other char devices:** `/dev/rtc0` (4), `/dev/null` (5), `/dev/zero` (6),
  `/dev/random` and `/dev/urandom` (7/8), `/dev/pcspk` (9), `/dev/pit0` (1),
  `/dev/mouse` (15), `/dev/kmsg` (16). The RNG is an xorshift128-style pool
  seeded from RTC/PIT/kernel-layout jitter and interrupt timing; it is not a
  hardware entropy source. The PC speaker uses PIT channel 2 and auto-silences
  from the timer tick.


## Tests

`tests/user/serial_shell_test.py` drives the serial console of QEMU over a
TCP chardev: it checks the `$` prompt is flushed and visible, echo of a
command, Up-arrow history recall (`ESC [ A`), and that Ctrl-C aborts the edit
line while keeping the shell alive (it runs with ISIG/ICANON/ECHO disabled in
the shell's own raw mode, children restore the saved cooked termios).


Cursor blink: `gfxcon_cursor_tick` is called from `timer_tick` (100 Hz); it
toggles the software cursor every 50 ticks (500 ms) on the graphics console.
Verified by two QEMU screendumps 0.25 s apart showing a 384-byte (8x16x3)
cursor-cell difference.
