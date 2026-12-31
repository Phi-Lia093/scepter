/* sudo - execute a command as root according to /etc/sudoers.
 * Installed setuid-root (04755).  Minimal policy format:
 *   user ALL=(ALL) ALL
 *   %group ALL=(ALL) ALL
 *   user ALL=(root) /bin/sh
 * Lines are matched literally by user/group and command path; there are no
 * wildcards and no shell is involved (the command is exec'd directly). */
#include "auth.h"
#include <sys/stat.h>

static int user_in_group(const char *user, gid_t gid, const char *groupname)
{
    struct group *gr = getgrnam(groupname);
    if (gr) {
        for (char **m = gr->gr_mem; m && *m; m++)
            if (strcmp(*m, user) == 0) return 1;
        if (gr->gr_gid == gid) return 1;
    }
    return 0;
}

/* Returns 1 if the sudoers policy lets `user` run `cmd`, else 0.
 * `*nopasswd` is set when the matching rule carries NOPASSWD:. */
static int sudo_allowed(const char *user, gid_t gid, const char *cmd, int *nopasswd)
{
    FILE *f = fopen("/etc/sudoers", "r");
    if (!f) return 0;
    char line[512];
    int allowed = 0;
    *nopasswd = 0;
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == '\n' || *p == '\0' || *p == '\r')
            continue;
        char *nl = strpbrk(p, "\r\n");
        if (nl) *nl = 0;
        char who[64];
        size_t wi = 0;
        while (*p && *p != ' ' && *p != '\t' && wi + 1 < sizeof(who))
            who[wi++] = *p++;
        who[wi] = 0;
        int match = 0;
        if (who[0] == '%') {
            match = user_in_group(user, gid, who + 1);
        } else {
            match = (strcmp(who, user) == 0);
        }
        if (!match)
            continue;
        while (*p == ' ' || *p == '\t') p++;
        int np = (strstr(p, "NOPASSWD:") != NULL);
        /* Skip the host field ("ALL"). */
        while (*p && *p != ' ' && *p != '\t') p++;
        while (*p == ' ' || *p == '\t') p++;
        /* Optional (runas) field. */
        if (*p == '(') {
            char *r = strchr(p, ')');
            if (r) p = r + 1;
        }
        while (*p == ' ' || *p == '\t') p++;
        /* Command field: "ALL" or a path (may be prefixed with NOPASSWD:). */
        if (np) {
            char *tag = strstr(p, "NOPASSWD:");
            if (tag) p = tag + 9;
            while (*p == ' ' || *p == '\t') p++;
        }
        char *end = p;
        while (*end && *end != ' ' && *end != '\t' && *end != ',') end++;
        char saved = *end;
        *end = 0;
        if (strcmp(p, "ALL") == 0 || strcmp(p, cmd) == 0) {
            allowed = 1;
            *nopasswd = np;
            *end = saved;
            break;
        }
        *end = saved;
    }
    fclose(f);
    return allowed;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: sudo [-u user] command [args...]\n");
        return 1;
    }
    if (geteuid() != 0) {
        fprintf(stderr, "sudo: must be setuid root\n");
        return 1;
    }
    int idx = 1;
    if (strcmp(argv[idx], "-u") == 0) {
        /* only root target supported in this minimal implementation */
        if (idx + 2 < argc && strcmp(argv[idx + 1], "root") == 0)
            idx += 2;
        else {
            fprintf(stderr, "sudo: only -u root is supported\n");
            return 1;
        }
    }
    if (idx >= argc) {
        fprintf(stderr, "usage: sudo [-u user] command [args...]\n");
        return 1;
    }
    const char *cmd = argv[idx];
    if (cmd[0] != '/') {
        fprintf(stderr, "sudo: command must be an absolute path\n");
        return 1;
    }

    struct passwd pw, *pres = NULL;
    char pbuf[1024];
    if (getpwuid_r(getuid(), &pw, pbuf, sizeof(pbuf), &pres) != 0 || !pres) {
        fprintf(stderr, "sudo: unknown invoking user\n");
        return 1;
    }
    int nopasswd = 0;
    if (!sudo_allowed(pw.pw_name, pw.pw_gid, cmd, &nopasswd)) {
        fprintf(stderr, "sudo: %s is not allowed to execute %s\n", pw.pw_name, cmd);
        return 1;
    }
    if (getuid() != 0 && !nopasswd) {
        char pwbuf[128];
        if (auth_read_password("Password: ", pwbuf, sizeof(pwbuf)) <= 0 ||
            auth_verify(pw.pw_name, pwbuf) != 0) {
            memset(pwbuf, 0, sizeof(pwbuf));
            fprintf(stderr, "sudo: authentication failure\n");
            auth_sleep();
            return 1;
        }
        memset(pwbuf, 0, sizeof(pwbuf));
    }

    /* Best-effort check: target must be a regular, root-owned file that is
     * not writable by group/other. */
    struct stat st;
    if (stat(cmd, &st) != 0 || !S_ISREG(st.st_mode)) {
        fprintf(stderr, "sudo: %s: not a regular file\n", cmd);
        return 1;
    }
    if (st.st_uid != 0 || (st.st_mode & 0022)) {
        fprintf(stderr, "sudo: %s: refusing unsafe executable\n", cmd);
        return 1;
    }

    /* Already euid 0 from setuid bit; make all IDs root and clean groups. */
    if (setgroups(0, NULL) != 0) { perror("setgroups"); return 1; }
    if (setresgid(0, 0, 0) != 0 || setresuid(0, 0, 0) != 0) {
        perror("sudo: setresuid");
        return 1;
    }

    char *env[] = {
        "HOME=/root", "USER=root", "LOGNAME=root",
        "PATH=/bin:/sbin:/usr/bin:/usr/sbin", "SHELL=/bin/sh",
        "TERM=linux", NULL
    };
    char *args[64];
    int n = 0;
    for (int i = idx; i < argc && n < 63; i++)
        args[n++] = argv[i];
    args[n] = NULL;
    execve(cmd, args, env);
    perror("sudo: execve");
    return 1;
}
