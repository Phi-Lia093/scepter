/* swapoff - disable a swap area, Linux i386 syscall 115 */
#include <stdio.h>
#include <unistd.h>
#include <sys/syscall.h>

int main(int argc, char *argv[])
{
    if (argc < 2) {
        fprintf(stderr, "usage: swapoff <path>\n");
        return 2;
    }
    long rc = syscall(115, argv[1]);
    if (rc < 0) {
        perror("swapoff");
        return 1;
    }
    return 0;
}
