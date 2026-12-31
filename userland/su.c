/* su - switch user.  Installed setuid-root (04755); a non-root invoker must
 * authenticate as the target user, root may switch without a password. */
#include "auth.h"

int main(int argc, char **argv)
{
    const char *target = "root";
    const char *cmd = NULL;
    int login_shell = 0;
    int target_set = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-") == 0 || strcmp(argv[i], "-l") == 0 ||
            strcmp(argv[i], "--login") == 0) {
            login_shell = 1;
        } else if (strcmp(argv[i], "-c") == 0) {
            if (i + 1 >= argc) { fprintf(stderr, "su: -c requires a command\n"); return 1; }
            cmd = argv[++i];
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "su: invalid option: %s\n", argv[i]);
            return 1;
        } else if (!target_set) {
            target = argv[i];
            target_set = 1;
        } else {
            fprintf(stderr, "su: unexpected argument: %s\n", argv[i]);
            return 1;
        }
    }

    struct passwd pw, *pres = NULL;
    char pbuf[1024];
    if (getpwnam_r(target, &pw, pbuf, sizeof(pbuf), &pres) != 0 || !pres) {
        fprintf(stderr, "su: unknown user: %s\n", target);
        return 1;
    }

    uid_t invoker = getuid();
    if (invoker != 0) {
        char pwbuf[128];
        if (auth_read_password("Password: ", pwbuf, sizeof(pwbuf)) <= 0 ||
            auth_verify(target, pwbuf) != 0) {
            memset(pwbuf, 0, sizeof(pwbuf));
            fprintf(stderr, "su: authentication failure\n");
            auth_sleep();
            return 1;
        }
        memset(pwbuf, 0, sizeof(pwbuf));
    }

    char home[256] = "/";
    char shell[256] = "/bin/sh";
    if (pw.pw_dir && pw.pw_dir[0]) snprintf(home, sizeof(home), "%s", pw.pw_dir);
    if (pw.pw_shell && pw.pw_shell[0]) snprintf(shell, sizeof(shell), "%s", pw.pw_shell);

    if (auth_switch_user(&pw) != 0) {
        fprintf(stderr, "su: failed to drop privileges\n");
        return 1;
    }
    if (login_shell || cmd) {
        if (chdir(home) != 0)
            chdir("/");
    }

    char *sh_argv[5];
    int n = 0;
    sh_argv[n++] = shell;
    if (cmd) {
        sh_argv[n++] = "-c";
        sh_argv[n++] = (char *)cmd;
    }
    sh_argv[n] = NULL;

    char hbuf[300], ubuf[300], sbuf[300];
    snprintf(hbuf, sizeof(hbuf), "HOME=%s", home);
    snprintf(ubuf, sizeof(ubuf), "USER=%s", pw.pw_name);
    snprintf(sbuf, sizeof(sbuf), "LOGNAME=%s", pw.pw_name);
    char *env[] = {
        hbuf, ubuf, sbuf, "PATH=/bin:/sbin:/usr/bin:/usr/sbin",
        "TERM=linux", "SHELL=/bin/sh", NULL
    };
    execve(shell, sh_argv, env);
    perror("su: execve");
    return 1;
}
