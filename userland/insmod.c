/* insmod - load a .kmod kernel module (SYS_INIT_MODULE = 128) */
#include <stdio.h>
#include <unistd.h>
#include <sys/syscall.h>

int main(int argc, char *argv[])
{
    if (argc < 2) {
        fprintf(stderr, "usage: insmod <module.kmod>\n");
        return 2;
    }
    long rc = syscall(128, argv[1]);
    if (rc < 0) {
        perror("insmod");
        return 1;
    }
    return 0;
}
