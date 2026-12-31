/* testmod - userland test driver for kmod syscalls:
 *   testmod load <path.kmod>
 *   testmod unload <name>
 *   testmod sym <symbol>         (symbol lookup via /proc/kallsyms, root only)
 */
#include <stdio.h>
#include <stdlib.h>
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
        FILE *f = fopen("/proc/kallsyms", "r");
        if (!f) {
            perror("testmod: /proc/kallsyms");
            return 1;
        }
        char line[512];
        unsigned long addr = 0;
        int found = 0;
        while (fgets(line, sizeof(line), f)) {
            char *type = strchr(line, ' ');
            if (!type) continue;
            while (*type == ' ') type++;
            char *name = strchr(type, ' ');
            if (!name) continue;
            *name++ = '\0';
            while (*name == ' ') name++;
            char *nl = strpbrk(name, "\r\n");
            if (nl) *nl = '\0';
            if (strcmp(name, argv[2]) == 0) {
                addr = strtoul(line, NULL, 16);
                found = 1;
                break;
            }
        }
        fclose(f);
        if (!found || addr == 0) {
            printf("testmod: symbol %s not found\n", argv[2]);
            return 1;
        }
        printf("testmod: %s = 0x%08lx\n", argv[2], addr);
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
