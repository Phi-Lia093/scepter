/* login - console login program (runs as root, started by init).
 * Prompts for user name and password, verifies against /etc/shadow using
 * crypt(3), drops privileges via setresgid/setresuid and execs the shell. */
#include "auth.h"

static void env_and_exec(const struct passwd *pw, int login_shell, char *const extra[])
{
    char home[256] = "/";
    char shell[256] = "/bin/sh";
    if (pw->pw_dir && pw->pw_dir[0])
        snprintf(home, sizeof(home), "%s", pw->pw_dir);
    if (pw->pw_shell && pw->pw_shell[0])
        snprintf(shell, sizeof(shell), "%s", pw->pw_shell);

    if (chdir(home) != 0)
        chdir("/");

    char *argv[8];
    int n = 0;
    if (login_shell) {
        char *p = strrchr(shell, '/');
        static char dash[256];
        snprintf(dash, sizeof(dash), "-%s", p ? p + 1 : shell);
        argv[n++] = dash;
    } else {
        argv[n++] = shell;
    }
    if (extra) {
        for (int i = 0; extra[i] && n < 7; i++)
            argv[n++] = extra[i];
    }
    argv[n] = NULL;

    char hbuf[300], ubuf[300], sbuf[300];
    snprintf(hbuf, sizeof(hbuf), "HOME=%s", home);
    snprintf(ubuf, sizeof(ubuf), "USER=%s", pw->pw_name);
    snprintf(sbuf, sizeof(sbuf), "LOGNAME=%s", pw->pw_name);
    char *env[] = {
        hbuf, ubuf, sbuf, "PATH=/bin:/sbin:/usr/bin:/usr/sbin",
        "TERM=linux", "SHELL=/bin/sh", NULL
    };
    execve(shell, argv, env);
    perror("execve");
    _exit(0);
}

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    if (geteuid() != 0) {
        fprintf(stderr, "login: must be run as root\n");
        return 1;
    }
    char user[64];
    for (int attempt = 0; attempt < 3; attempt++) {
        write(1, "scepter login: ", 15);
        int n = 0, c;
        while (n < (int)sizeof(user) - 1 && read(0, &c, 1) == 1) {
            if (c == '\n' || c == '\r') break;
            if (c == 127 || c == 8) { if (n) n--; continue; }
            user[n++] = (char)c;
        }
        user[n] = 0;

        struct passwd pw, *pres = NULL;
        char pbuf[1024];
        if (n == 0 || getpwnam_r(user, &pw, pbuf, sizeof(pbuf), &pres) != 0 || !pres) {
            write(1, "Login incorrect\n", 16);
            auth_sleep();
            continue;
        }
        char pwbuf[128];
        int pn = auth_read_password("Password: ", pwbuf, sizeof(pwbuf));
        if (pn <= 0 || auth_verify(user, pwbuf) != 0) {
            memset(pwbuf, 0, sizeof(pwbuf));
            write(1, "Login incorrect\n", 16);
            auth_sleep();
            continue;
        }
        memset(pwbuf, 0, sizeof(pwbuf));
        if (auth_switch_user(&pw) != 0) {
            write(2, "login: failed to drop privileges\n", 34);
            return 1;
        }
        env_and_exec(&pw, 0, NULL);
        return 1;
    }
    return 1;
}
