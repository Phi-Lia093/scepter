#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#define CLONE_NEWNET 0x40000000

int main(void)
{
    setbuf(stdout, NULL);
    struct sockaddr_in a; memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET; a.sin_port = htons(45678);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    int root_fd = socket(AF_INET, SOCK_DGRAM, 0);
    int rb = bind(root_fd, (struct sockaddr *)&a, sizeof(a));
    pid_t pid = fork();
    if (pid == 0) {
        long u = syscall(310, CLONE_NEWNET);
        close(root_fd);
        int fd = socket(AF_INET, SOCK_DGRAM, 0);
        errno = 0;
        int b = bind(fd, (struct sockaddr *)&a, sizeof(a));
        int be = errno;
        ssize_t s = sendto(fd, "child", 5, 0, (struct sockaddr *)&a, sizeof(a));
        char buf[32]; memset(buf, 0, sizeof(buf));
        ssize_t r = recvfrom(fd, buf, sizeof(buf), 0, 0, 0);
        int ok = (u == 0 && fd >= 0 && b == 0 && s == 5 && r == 5 && !strcmp(buf, "child"));
        _exit(ok ? 0 : 5);
    }
    int st = 0; waitpid(pid, &st, 0);
    int cok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
    char buf[32]; memset(buf, 0, sizeof(buf));
    errno = 0;
    ssize_t r0 = recvfrom(root_fd, buf, sizeof(buf), MSG_DONTWAIT, 0, 0);
    int isolated = (r0 < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
    ssize_t s = sendto(root_fd, "root", 4, 0, (struct sockaddr *)&a, sizeof(a));
    memset(buf, 0, sizeof(buf));
    ssize_t r = recvfrom(root_fd, buf, sizeof(buf), 0, 0, 0);
    int rok = (rb == 0 && s == 4 && r == 4 && !strcmp(buf, "root"));
    int ok = cok && isolated && rok;
    printf("NETNS child=%d isolated=%d root=%d r0=%d errno=%d\n", cok, isolated, rok, (int)r0, errno);
    printf(ok ? "NET NS OK\n" : "NET NS FAIL\n");
    return 0;
}
