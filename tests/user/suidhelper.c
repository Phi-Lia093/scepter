/* suidhelper - prints credentials and tries to read /etc/shadow.
 * Used by permtest to verify setuid-root exec semantics. */
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>

int main(void)
{
    int can_read_shadow = (open("/etc/shadow", O_RDONLY) >= 0);
    printf("SUIDHELPER uid=%u euid=%u gid=%u egid=%u shadow=%d\n",
           (unsigned)getuid(), (unsigned)geteuid(),
           (unsigned)getgid(), (unsigned)getegid(), can_read_shadow);
    return 0;
}
