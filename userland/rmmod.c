/* rmmod - unload a .kmod kernel module (SYS_DELETE_MODULE = 129) */
#include <stdio.h>
#include <unistd.h>
#include <sys/syscall.h>

int main(int argc, char *argv[])
{
    if (argc < 2) {
        fprintf(stderr, "usage: rmmod <module>\n");
        return 2;
    }
    long rc = syscall(129, argv[1]);
    if (rc < 0) {
        perror("rmmod");
        return 1;
    }
    return 0;
}
