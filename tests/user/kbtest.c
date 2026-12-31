/* tests/user/kbtest.c - read from /dev/tty1 (PS/2 keyboard path) and dump
 * received bytes to /dev/ttyS0 so a host-side test can check them. */
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>

int main(void)
{
    int out = open("/dev/ttyS0", O_WRONLY);
    int fd = open("/dev/tty1", O_RDWR);
    if (out < 0 || fd < 0) {
        if (out >= 0) dprintf(out, "KBTEST: open failed out=%d fd=%d\n", out, fd);
        return 1;
    }
    dprintf(out, "KBTEST: ready\n");
    for (int i = 0; i < 8; i++) {
        char c = 0;
        int n = read(fd, &c, 1);
        if (n < 0) {
            dprintf(out, "KBTEST: read err\n");
            break;
        }
        if (n == 0)
            break;
        dprintf(out, "KBTEST: byte %02x (%c)\n", (unsigned char)c,
                (c >= 32 && c < 127) ? c : '.');
        if (c == '\n')
            break;
    }
    dprintf(out, "KBTEST: done\n");
    close(fd);
    close(out);
    return 0;
}
