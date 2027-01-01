#ifndef KERNEL_KALLSYMS_H
#define KERNEL_KALLSYMS_H

#include <stdint.h>
#include <stddef.h>

/* KALLSYMS interface: kernel symbol lookup by name, backed by a table
 * generated at build time (tools/gen_kallsyms.sh) from exported symbols.
 * Used by the kmod loader to resolve undefined symbols. */
uintptr_t kallsyms_lookup(const char *name);

/* Iterate the exported symbol table: returns 1 and fills name and addr for
 * index i, or 0 when the index is out of range. */
int kallsyms_at(size_t i, const char **name, uintptr_t *addr);

size_t kallsyms_count(void);

/* Hashes are not used; linear search keeps the table small (few hundred
 * entries at most). */

#endif /* KERNEL_KALLSYMS_H */
