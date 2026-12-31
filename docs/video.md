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


### Remaining terminal features (2026-12-31, second pass)

- Extended SGR attributes: bold (brighten fg), faint/dim (`2`, darken fg),
  italic (`3`, skewed glyph rows), underline (`4`, bottom two scanlines),
  blink (`5/6`, 500 ms on/off phase from the timer tick), reverse (`7`);
  resets `22/23/24/25/27` and default colours `39/49`.  The graphics console
  keeps a per-cell style byte alongside the VGA character/attribute cell;
  the VGA text backend ignores style bits it cannot represent in text cells.
- Alternate screen buffers (`CSI ?47 h/l`, `?1047 h/l` (clear on enter),
  `?1049 h/l` (save/restore cursor + clear alt on enter)); switching swaps
  cell and style buffers and repaints; `?1048` saves/restores the cursor.
- DCH/ICH (CSI P / @) now move both characters and style attributes and
  immediately redraw the affected row on the active VT; ECH/erase helpers
  draw directly too.
- Scroll regions work in the VT cell model and are mirrored to the graphics
  console: scrolling only moves rows inside the DECSTBM region and redraws
  exactly those rows (no stale software-scroll on gfxcon).  Newline at the
  bottom margin scrolls the active region.
- Legacy `TCGETA/TCSETA/TCSETAW/TCSETAF` (struct `kernel_termio`, 8 control
  chars mapped to VINTR/VQUIT/VERASE/VKILL/VEOF/VEOL/VMIN/VTIME) in both the
  virtual tty and serial ttys.
- Serial line programming from `c_cflag`: baud code (B0..B4000000) programs
  the 16550 divisor latch; CS5-8, CSTOPB, PARENB/PARODD program the LCR;
  TIOCMGET/TIOCMSET/TIOCMBIS/TIOCMBIC drive/read real UART MCR/MSR lines
  (DTR, RTS, CTS, DSR, RI, DCD) on serial ttys (virtual ttys accept the
  modem ioctls as no-ops).
- Userland tests: tests/user/ttytest.c (TCGETA/TCSETA/TCSETAW/F, FIONREAD,
  TIOCMGET DTR/RTS, B9600 baud round-trip over the serial shell) passes;
  tests/user/ansitest.c exercises bold/dim/italic/underline/blink, DCH/ICH,
  scroll region, alt screen, DSR/DA and cursor visibility on /dev/tty1 with
  a screendump showing the styled colours.
