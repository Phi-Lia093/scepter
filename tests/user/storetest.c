/* tests/user/storetest.c - userland checks for storage ioctls and rlimits.
 * Run from /etc/rc on the test disk root; prints STORETEST: lines. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>

#define BLOCK_IOCTL_MEDIA_UPDATE  0x424D0001u
#define BLOCK_IOCTL_GET_SECTORS   0x424D0002u
#define BLOCK_IOCTL_GET_MEDIA     0x424D0003u

int main(void)
{
    int fd = open("/dev/fd0", O_RDONLY);
    if (fd >= 0) {
        int sectors = ioctl(fd, BLOCK_IOCTL_GET_SECTORS, 0);
        printf("STORETEST: fd0 sectors=%d media? ", sectors);
        printf("%d\n", ioctl(fd, BLOCK_IOCTL_GET_MEDIA, 0));
        int r = ioctl(fd, BLOCK_IOCTL_MEDIA_UPDATE, 0);
        printf("STORETEST: media-update rc=%d\n", r);
        sectors = ioctl(fd, BLOCK_IOCTL_GET_SECTORS, 0);
        printf("STORETEST: fd0 sectors after update=%d\n", sectors);
        close(fd);
    } else {
        printf("STORETEST: cannot open /dev/fd0 errno=%d\n", errno);
    }

    /* RLIMIT_MEMLOCK: default 0 in Scepter; mlock of a page should fail. */
    void *q = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (q != MAP_FAILED) {
        *(char *)q = 1;
        int r = mlock(q, 4096);
        printf("STORETEST: mlock default %s\n",
               r < 0 ? "FAILED(expected)" : "OK(unexpected)");
        munlock(q, 4096);
        munmap(q, 4096);
    }
    /* RLIMIT_AS: map should fail when the limit is tiny. */
    struct rlimit rl;
    rl.rlim_cur = rl.rlim_max = 1024 * 1024;  /* 1 MiB */
    setrlimit(RLIMIT_AS, &rl);
    void *p = mmap(NULL, 64 * 1024 * 1024, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    printf("STORETEST: rlimit-as mmap 64M %s\n",
           p == MAP_FAILED ? "FAILED(expected)" : "OK(unexpected)");
    if (p != MAP_FAILED)
        munmap(p, 64 * 1024 * 1024);

    printf("STORETEST: done\n");
    return 0;
}
