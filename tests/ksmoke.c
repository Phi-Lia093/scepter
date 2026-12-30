/* tests/ksmoke.c - kmod smoke test: proves a module can call an exported
 * kernel symbol (printk) and that its init/exit lifecycle runs.  The
 * KALLSYMS user interface itself is exercised from userland (syscall 454). */
#include <kmod/kmod.h>

static unsigned int counter;

int kmod_init(void)
{
    counter++;
    printk("[ksmoke] init (counter=%u)\n", counter);
    return 0;
}

void kmod_exit(void)
{
    printk("[ksmoke] exit (counter=%u)\n", counter);
}
