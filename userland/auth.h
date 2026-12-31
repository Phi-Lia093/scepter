#ifndef USERLAND_AUTH_H
#define USERLAND_AUTH_H
/* Shared authentication helpers for login(1), su(1) and sudo(1).
 * Included as a header (not compiled on its own).  Uses musl's crypt(3)
 * with the shadow $6$ (SHA-512) hashes from /etc/shadow. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <termios.h>
#include <errno.h>
#include <pwd.h>
#include <shadow.h>
#include <grp.h>
#include <crypt.h>
#include <time.h>
#include <sys/syscall.h>

/* Read a line from a tty with echo disabled.  Returns length or -1. */
static int auth_read_password(const char *prompt, char *buf, size_t sz)
{
    int fd = open("/dev/tty", O_RDWR);
    if (fd < 0)
        fd = STDIN_FILENO;
    struct termios oldt, newt;
    int have_t = (tcgetattr(fd, &oldt) == 0);
    if (have_t) {
        newt = oldt;
        newt.c_lflag &= ~(tcflag_t)(ECHO | ISIG);
        tcsetattr(fd, TCSANOW, &newt);
    }
    if (prompt)
        write(fd, prompt, strlen(prompt));
    size_t n = 0;
    int c;
    while (n + 1 < sz) {
        int r = (int)read(fd, &c, 1);
        (void)r;
        if (r <= 0 || c == '\n' || c == '\r')
            break;
        if (c == 4 && n == 0) { n = 0; break; }
        if (c == 127 || c == 8) { if (n) n--; continue; }
        buf[n++] = (char)c;
    }
    buf[n] = 0;
    if (have_t)
        tcsetattr(fd, TCSANOW, &oldt);
    write(fd, "\n", 1);
    if (fd != STDIN_FILENO)
        close(fd);
    return (int)n;
}

/* Compare in constant time. */
static int auth_ct_equal(const char *a, const char *b)
{
    size_t la = strlen(a), lb = strlen(b);
    unsigned char d = (unsigned char)(la ^ lb);
    size_t n = la < lb ? la : lb;
    for (size_t i = 0; i < n; i++)
        d |= (unsigned char)(a[i] ^ b[i]);
    return d == 0;
}

/* Verify a password for a user against /etc/shadow.  Returns 0 on success,
 * -1 on failure/locked account. */
static int auth_verify(const char *user, const char *pw)
{
    struct spwd sp, *spres = NULL;
    char buf[512];
    if (!user || !*user || strchr(user, ':') || strchr(user, '/'))
        return -1;
    if (getspnam_r(user, &sp, buf, sizeof(buf), &spres) != 0 || !spres)
        return -1;
    const char *hash = sp.sp_pwdp;
    if (!hash || !*hash || hash[0] == '!' || hash[0] == '*')
        return -1;      /* locked */
    char *got = crypt(pw, hash);
    if (!got)
        return -1;
    return auth_ct_equal(got, hash) ? 0 : -1;
}

/* Drop to the target user's UID/GID and supplementary groups.  Must be
 * called while still root (setuid-root or real root).  Never returns on
 * failure in the caller (caller checks return). */
/* Parse /etc/group ourselves (musl getgrouplist tries nscd over sockets,
 * which this kernel does not implement) and set supplementary groups with
 * the 32-bit setgroups32 syscall.  Returns 0 on success. */
static int auth_set_groups(const char *user, gid_t primary)
{
    gid_t list[16];
    int n = 0;
    if (n < 16) list[n++] = primary;
    FILE *f = fopen("/etc/group", "r");
    if (f) {
        char line[512];
        while (fgets(line, sizeof(line), f) && n < 16) {
            char *nl = strpbrk(line, "\r\n");
            if (nl) *nl = 0;
            if (!line[0] || line[0] == '#') continue;
            char *c1 = strchr(line, ':');
            if (!c1) continue;
            char *c2 = strchr(c1 + 1, ':');
            if (!c2) continue;
            char *c3 = strchr(c2 + 1, ':');
            if (!c3) continue;
            char *endp = NULL;
            long gid = strtol(c2 + 1, &endp, 10);
            if (gid < 0 || gid > 65535) continue;
            if (strstr(c3 + 1, user) == NULL) continue;
            int present = 0;
            for (int i = 0; i < n; i++) if (list[i] == (gid_t)gid) present = 1;
            if (!present) list[n++] = (gid_t)gid;
        }
        fclose(f);
    }
    long r = syscall(206 /* setgroups32 */, (long)n, list);
    return r == 0 ? 0 : -1;
}

static int auth_switch_user(const struct passwd *pw)
{
    if (auth_set_groups(pw->pw_name, pw->pw_gid) != 0)
        return -1;
    /* Use the 32-bit identity syscalls directly: musl's setresuid/setresgid
     * wrappers go through __synccall (thread coordination) which relies on
     * kernel facilities this OS does not provide. */
    if (syscall(210 /* setresgid32 */, (long)pw->pw_gid, (long)pw->pw_gid,
                (long)pw->pw_gid) != 0)
        return -1;
    if (syscall(208 /* setresuid32 */, (long)pw->pw_uid, (long)pw->pw_uid,
                (long)pw->pw_uid) != 0)
        return -1;
    if (getuid() != pw->pw_uid || geteuid() != pw->pw_uid)
        return -1;
    if (getgid() != pw->pw_gid || getegid() != pw->pw_gid)
        return -1;
    return 0;
}

static void auth_sleep(void)
{
    struct timespec ts = { 1, 0 };
    nanosleep(&ts, NULL);
}

#endif
