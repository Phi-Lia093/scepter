/* tests/user/ansitest.c - exercise extended ANSI sequences on /dev/tty1 */
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <string.h>

int main(void)
{
    int fd = open("/dev/tty1", O_WRONLY);
    if (fd < 0)
        return 1;
    const char *seqs[] = {
        "\033[2J\033[H",
        "\033[0mnormal \033[1;31mboldred \033[0m\033[2;37mdimwhite \033[0m",
        "\033[3mitalic \033[4munderline \033[5mblink \033[0m\n",
        "\033[31mABCDEFGH\033[0D\033[2P\033[0m\n",   /* DCH 2 */
        "\033[K\033[1G\033[3@XY\033[0m\n",           /* ICH 3 */
        "\033[2;4r\033[5;1Hline5\033[4;1Hline4\033[3;1Hscroll\033[0m",
        "\033[?1049h\033[2J\033[Halt screen text",
        "\033[?1049l",
        "\033[?25l\033[?25h",
        "\033[6n\033[c",
        "\r\nANSITEST-DONE\n",
        NULL
    };
    for (int i = 0; seqs[i]; i++)
        write(fd, seqs[i], strlen(seqs[i]));
    close(fd);
    return 0;
}
