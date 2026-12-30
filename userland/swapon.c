/* swapon - enable a swap area (partition or file), Linux i386 syscall 87 */
#include <stdio.h>
#include <unistd.h>
#include <sys/syscall.h>

int main(int argc, char *argv[])
{
    if (argc < 2) {
        fprintf(stderr, "usage: swapon <path>\n");
        return 2;
    }
    long rc = syscall(87, argv[1], 0);
    if (rc < 0) {
        perror("swapon");
        return 1;
    }
    return 0;
}
