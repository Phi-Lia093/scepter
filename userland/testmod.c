/* testmod - userland test driver for kmod syscalls:
 *   testmod load <path.kmod>
 *   testmod unload <name>
 *   testmod sym <symbol>         (KALLSYMS lookup via syscall 454)
 */
#include <stdio.h>
#include <unistd.h>
#include <string.h>
#include <sys/syscall.h>

int main(int argc, char *argv[])
{
    if (argc < 3) {
        fprintf(stderr, "usage: testmod load <path> | unload <name> | sym <symbol>\n");
        return 2;
    }
    long rc;
    if (strcmp(argv[1], "load") == 0)
        rc = syscall(128, argv[2]);
    else if (strcmp(argv[1], "unload") == 0)
        rc = syscall(129, argv[2]);
    else if (strcmp(argv[1], "sym") == 0) {
        rc = syscall(454, argv[2]);
        if (rc <= 0) {
            printf("testmod: symbol %s not found\n", argv[2]);
            return 1;
        }
        printf("testmod: %s = 0x%08lx\n", argv[2], (unsigned long)rc);
        return 0;
    } else {
        fprintf(stderr, "usage: testmod load <path> | unload <name> | sym <symbol>\n");
        return 2;
    }
    if (rc < 0) {
        perror("testmod");
        return 1;
    }
    return 0;
}
