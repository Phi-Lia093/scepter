/* Bootstrap KALLSYMS table used while linking the table-less kernel ELF.
 * tools/gen_kallsyms.sh derives the real table from that ELF. */
#include "kernel/kallsyms.h"

size_t kallsyms_count(void) { return 0; }

int kallsyms_at(size_t i, const char **name, uintptr_t *addr)
{
    (void)i;
    (void)name;
    (void)addr;
    return 0;
}

uintptr_t kallsyms_lookup(const char *name)
{
    (void)name;
    return 0;
}
