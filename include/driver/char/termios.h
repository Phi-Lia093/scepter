#ifndef TERMIOS_H
#define TERMIOS_H

#include <stdint.h>

/* =========================================================================
 * Linux i386 termios definitions (the kernel-internal view of the Linux ABI).
 *
 * Values follow Linux i386 so user programs written against the libc
 * header behave identically.  Only the subset the TTY driver understands
 * is honoured; the rest are stored but ignored.
 * ========================================================================= */

#define NCCS 32

/* c_cc[] indices */
#define VINTR   0
#define VQUIT   1
#define VERASE  2
#define VKILL   3
#define VEOF    4
#define VTIME   5
#define VMIN    6
#define VSWTC   7
#define VSTART  8
#define VSTOP   9
#define VSUSP   10
#define VEOL    11
#define VREPRINT 12
#define VDISCARD 13
#define VWERASE 14
#define VLNEXT  15
#define VEOL2   16

/* c_iflag */
#define IGNBRK  0x0001
#define BRKINT  0x0002
#define IGNPAR  0x0004
#define PARMRK  0x0008
#define INPCK   0x0010
#define ISTRIP  0x0020
#define INLCR   0x0040
#define IGNCR   0x0080
#define ICRNL   0x0100
#define IUCLC   0x0200
#define IXON    0x0400
#define IXANY   0x0800
#define IXOFF   0x1000
#define IMAXBEL 0x2000
#define IUTF8   0x4000

/* c_oflag */
#define OPOST   0x0001
#define OLCUC   0x0002
#define ONLCR   0x0004
#define OCRNL   0x0008
#define ONOCR   0x0010
#define ONLRET  0x0020
#define OFILL   0x0040
#define OFDEL   0x0080

/* c_cflag */
#define CSIZE   0x0030
#define CS5     0x0000
#define CS6     0x0010
#define CS7     0x0020
#define CS8     0x0030
#define CSTOPB  0x0040
#define CREAD   0x0080
#define PARENB  0x0100
#define PARODD  0x0200
#define HUPCL   0x0400
#define CLOCAL  0x0800

/* baud rate code bits in c_cflag (Linux i386 asm-generic values) */
#define CBAUD   0x100F
#define CBAUDEX 0x1000
#define B0       0
#define B50      1
#define B75      2
#define B110     3
#define B134     4
#define B150     5
#define B200     6
#define B300     7
#define B600     8
#define B1200    9
#define B1800    10
#define B2400    11
#define B4800    12
#define B9600    13
#define B19200   14
#define B38400   15
#define B57600   0x1001
#define B115200  0x1002
#define B230400  0x1003
#define B460800  0x1004
#define B500000  0x1005
#define B576000  0x1006
#define B921600  0x1007
#define B1000000 0x1008
#define B1152000 0x1009
#define B1500000 0x100A
#define B2000000 0x100B
#define B3000000 0x100C
#define B3500000 0x100D
#define B4000000 0x100E
#define CRTSCTS  0x80000000

/* c_lflag */
#define ISIG    0x0001
#define ICANON  0x0002
#define XCASE   0x0004
#define ECHO    0x0008
#define ECHOE   0x0010
#define ECHOK   0x0020
#define ECHONL  0x0040
#define NOFLSH  0x0080
#define TOSTOP  0x0100
#define ECHOCTL 0x0200
#define ECHOPRT 0x0400
#define ECHOKE  0x0800
#define FLUSHO  0x1000
#define PENDIN  0x2000
#define IEXTEN  0x8000

/* Linux i386 struct termios (60 bytes).  This is the userspace ABI used by
 * musl and the rebuilt userland; the kernel's tty state keeps the same
 * layout so TCGETS/TCSETS can copy it directly. */
struct linux_termios {
    uint32_t c_iflag;
    uint32_t c_oflag;
    uint32_t c_cflag;
    uint32_t c_lflag;
    uint8_t  c_line;
    uint8_t  c_cc[NCCS];
    uint32_t c_ispeed;
    uint32_t c_ospeed;
};

/* ioctl commands (Linux-compatible) */
#define TCGETS    0x5401
#define TCSETS    0x5402
#define TCSETSW   0x5403
#define TCSETSF   0x5404
#define TCGETA    0x5405
#define TCSETA    0x5406
#define TIOCSCTTY 0x540E
#define TIOCGPGRP 0x540F
#define TIOCSPGRP 0x5410
#define TIOCNOTTY 0x5422
#define TIOCOUTQ  0x5411
#define TIOCSTI   0x5412
#define TIOCGWINSZ 0x5413
#define TIOCSWINSZ 0x5414
#define TCSETAW   0x5407
#define TCSETAF   0x5408
#define TCSBRK    0x5409
#define TCXONC    0x540A
#define TCFLSH    0x540B
#define TIOCMGET  0x5415
#define TIOCMBIS  0x5416
#define TIOCMBIC  0x5417
#define TIOCMSET  0x5418
#define TIOCGSOFTCAR 0x5419
#define TIOCSSOFTCAR 0x541A
#define TIOCINQ   0x541B   /* FIONREAD */
#define FIONREAD  0x541B
#define TIOCGSID  0x5429

/* tcflush arg values */
#define TCIFLUSH  0
#define TCOFLUSH  1
#define TCIOFLUSH 2
/* tcflow arg values */
#define TCOOFF    0
#define TCOON     1
#define TCIOFF    2
#define TCION     3
/* modem line bits */
#define TIOCM_LE    0x001
#define TIOCM_DTR   0x002
#define TIOCM_RTS   0x004
#define TIOCM_ST    0x008
#define TIOCM_SR    0x010
#define TIOCM_CTS   0x020
#define TIOCM_CAR   0x040
#define TIOCM_RNG   0x080
#define TIOCM_DSR   0x100
#define TIOCM_CD    TIOCM_CAR
#define TIOCM_RI    TIOCM_RNG

/* Scepter virtual terminal control ioctls */
#define VT_GETACTIVE  0x5601   /* return active VT index (0-based) */
#define VT_SETACTIVE  0x5602   /* arg = target VT index */
#define VT_GETCOUNT   0x5603   /* number of configured VTs */

/* Legacy 4.3BSD-style termio (Linux ABI): 8 control chars, 16-bit flags. */
#define TERMIO_NCC 8
struct linux_termio {
    uint16_t c_iflag;
    uint16_t c_oflag;
    uint16_t c_cflag;
    uint16_t c_lflag;
    uint8_t  c_line;
    uint8_t  c_cc[TERMIO_NCC];
};

/* struct winsize (Linux) */
struct linux_winsize {
    uint16_t ws_row;
    uint16_t ws_col;
    uint16_t ws_xpixel;
    uint16_t ws_ypixel;
};

#endif /* TERMIOS_H */
