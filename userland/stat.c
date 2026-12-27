/* stat - display file or filesystem status */
#include <stdio.h>
#include <sys/stat.h>
#include <time.h>
#include <string.h>

static const char *type_name(mode_t m)
{
    if (S_ISREG(m)) return "regular file";
    if (S_ISDIR(m)) return "directory";
    if (S_ISCHR(m)) return "character device";
    if (S_ISBLK(m)) return "block device";
    if (S_ISLNK(m)) return "symbolic link";
    return "unknown";
}

int main(int argc, char *argv[])
{
    if (argc < 2) {
        fprintf(stderr, "usage: stat FILE...\n");
        return 1;
    }

    for (int a = 1; a < argc; a++) {
        struct stat st;
        if (stat(argv[a], &st) < 0) {
            fprintf(stderr, "stat: %s: no such file\n", argv[a]);
            continue;
        }

        printf("  File: %s\n", argv[a]);
        printf("  Size: %llu\t\tType: %s\n", (unsigned long long)st.st_size, type_name(st.st_mode));
        printf("  Inode: %llu\n", (unsigned long long)st.st_ino);
        if (st.st_mtim.tv_sec) {
            time_t t = (time_t)st.st_mtim.tv_sec;
            char buf[64];
            strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", localtime(&t));
            printf("  Modify: %s\n", buf);
        }
        printf("\n");
    }
    return 0;
}
