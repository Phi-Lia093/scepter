/* tests/user/ttytest.c - exercise termios/legacy termio/modem/flow ioctls on
 * the current tty (run from the serial shell: ttyS0). */
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <termios.h>
#include <sys/ioctl.h>

#define TCSETAW 0x5407
#define TCSETAF 0x5408
#define TIOCMGET 0x5415
#define TIOCMSET 0x5418

struct termio_legacy {
    unsigned short c_iflag, c_oflag, c_cflag, c_lflag;
    unsigned char c_line;
    unsigned char c_cc[8];
};

int main(void)
{
    struct termios t, t2, orig;
    int fail = 0;
    if (tcgetattr(0, &t) != 0) { printf("ttytest: tcgetattr failed\n"); return 1; }
    orig = t;
    printf("TTYTEST: termios got ispeed=%u ospeed=%u cflag=%08x lflag=%08x\n",
           (unsigned)cfgetispeed(&t), (unsigned)cfgetospeed(&t),
           (unsigned)t.c_cflag, (unsigned)t.c_lflag);

    /* legacy termio round-trip */
    struct termio_legacy to;
    memset(&to, 0, sizeof(to));
    if (ioctl(0, TCGETA, &to) != 0) { printf("TTYTEST: TCGETA failed errno=%d\n", errno); fail = 1; }
    else if ((to.c_lflag & (ICANON | ECHO)) != (t.c_lflag & (ICANON | ECHO))) {
        printf("TTYTEST: termio flags mismatch\n"); fail = 1;
    } else printf("TTYTEST: TCGETA ok lflag=%04x\n", to.c_lflag);

    /* turn off ECHO using legacy TCSETA and confirm with TCGETS */
    struct termio_legacy mod = to;
    mod.c_lflag &= ~(ICANON | ECHO);
    if (ioctl(0, TCSETA, &mod) != 0) { printf("TTYTEST: TCSETA failed\n"); fail = 1; }
    tcgetattr(0, &t2);
    if (t2.c_lflag & (ICANON | ECHO)) { printf("TTYTEST: TCSETA did not apply\n"); fail = 1; }
    else printf("TTYTEST: TCSETA applied\n");
    tcsetattr(0, TCSANOW, &t);   /* restore */

    /* termio TCSETAW/TCSETAF accepted */
    if (ioctl(0, TCSETAW, &to) != 0 || ioctl(0, TCSETAF, &to) != 0)
        { printf("TTYTEST: TCSETAW/F failed\n"); fail = 1; }
    else printf("TTYTEST: TCSETAW/TCSETAF ok\n");

    /* FLUSH / FLOW / FIONREAD */
    if (ioctl(0, TCFLSH, TCIFLUSH) != 0) { printf("TTYTEST: TCFLSH failed\n"); fail = 1; }
    if (ioctl(0, TCXONC, TCOOFF) != 0 || ioctl(0, TCXONC, TCOON) != 0)
        { printf("TTYTEST: TCXONC failed\n"); fail = 1; }
    int avail = -1;
    if (ioctl(0, FIONREAD, &avail) != 0) { printf("TTYTEST: FIONREAD failed\n"); fail = 1; }
    else printf("TTYTEST: FIONREAD=%d\n", avail);

    /* modem lines on the UART: DTR/RTS should be set */
    int bits = 0;
    if (ioctl(0, TIOCMGET, &bits) != 0) { printf("TTYTEST: TIOCMGET failed\n"); fail = 1; }
    else printf("TTYTEST: TIOCMGET=%x DTR=%d RTS=%d\n", bits,
                (bits & TIOCM_DTR) ? 1 : 0, (bits & TIOCM_RTS) ? 1 : 0);
    ioctl(0, TIOCMSET, &bits);

    /* baud change: B9600 -> verify cfgetospeed, then restore */
    cfsetospeed(&t, B9600); cfsetispeed(&t, B9600);
    if (tcsetattr(0, TCSANOW, &t) != 0) { printf("TTYTEST: set B9600 failed\n"); fail = 1; }
    else {
        tcgetattr(0, &t2);
        printf("TTYTEST: baud after set=%u (expect %u)\n",
               (unsigned)cfgetospeed(&t2), (unsigned)B9600);
        if (cfgetospeed(&t2) != B9600) fail = 1;
    }
    tcsetattr(0, TCSANOW, &orig);   /* restore original line settings */

    printf("TTYTEST: result=%s\n", fail ? "FAIL" : "PASS");
    return fail;
}
