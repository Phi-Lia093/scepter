/* reboot/poweroff/halt - control the machine.
 * Behavior depends on argv[0]: reboot -> restart, poweroff -> ACPI off,
 * halt -> halt the CPU. */
#include "stdio.h"
#include "string.h"
#include "sys/reboot.h"

int main(int argc, char *argv[])
{
    (void)argc;
    const char *base = strrchr(argv[0], '/');
    base = base ? base + 1 : argv[0];

    int cmd;
    if (strcmp(base, "poweroff") == 0)
        cmd = RB_POWER_OFF;
    else if (strcmp(base, "halt") == 0)
        cmd = RB_HALT_SYSTEM;
    else
        cmd = RB_AUTOBOOT;

    reboot(cmd);
    fprintf(stderr, "%s: reboot failed\n", base);
    return 1;
}
