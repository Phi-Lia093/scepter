#!/usr/bin/env bash
# Generate build/kallsyms_data.c from an ELF using llvm-nm.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=tools/lib.sh
. "$SCRIPT_DIR/lib.sh"

[ "$#" -eq 2 ] || die "usage: gen_kallsyms.sh KERNEL.elf OUT.c"
elf=$1
out=$2
NM="${NM:-${SCEPTER_NM:-llvm-nm}}"
need_cmd "$NM" "set NM=... or SCEPTER_NM=..."
need_file "$elf"
mkdir -p "$(dirname "$out")"

tmp="$(mktemp)"
trap 'rm -f "$tmp"' EXIT

# Keep only global T/D/R/B symbols.  The awk program mirrors the former
# Python generator's filters and sorts/caps the exported table.
"$NM" "$elf" | awk '
function keep(name, kind,    skip) {
    if (kind !~ /^[TDRB]$/) return 0
    if (name !~ /^[A-Za-z_][A-Za-z0-9_]*$/) return 0
    if (name ~ /^(kallsyms_|kmod_|__kallsyms|_start|\.|KERNEL_VMA$)/) return 0
    if (name ~ /^(__cxa|__stack|__udiv|__umod|__div)/) return 0
    skip = " __bss_start __bss_end kernel_end boot_page_directory boot_pae_pdpt boot_page_tables boot_stack_guard kernel_page_table boot_console boot_root_spec g_cpu_info g_boot_info sys_utsname kernel_task current "
    if (index(skip, " " name " ") != 0) return 0
    return 1
}
NF == 3 && keep($3, $2) { print $3 }
' | LC_ALL=C sort -u | awk 'NR <= 700' >"$tmp"

count="$(awk 'END { print NR }' "$tmp")"
{
    printf '%s\n' '/* Auto-generated KALLSYMS table (do not edit). */'
    printf '%s\n' '#include "kernel/kallsyms.h"'
    printf '%s\n' 'extern uintptr_t kallsyms_lookup(const char *name);'
    printf '%s\n' 'struct kallsyms_ent { const char *name; uintptr_t addr; };'
    while IFS= read -r name; do
        printf 'extern char %s[];\n' "$name"
    done <"$tmp"
    printf '%s\n' 'static const struct kallsyms_ent kallsyms_table[] = {'
    while IFS= read -r name; do
        printf '    { "%s", (uintptr_t)%s },\n' "$name" "$name"
    done <"$tmp"
    cat <<'EOF'
};
#define KALLSYMS_N (sizeof(kallsyms_table)/sizeof(kallsyms_table[0]))
size_t kallsyms_count(void) { return KALLSYMS_N; }
int kallsyms_at(size_t i, const char **name, uintptr_t *addr) {
    if (i >= KALLSYMS_N) return 0;
    if (name) *name = kallsyms_table[i].name;
    if (addr) *addr = kallsyms_table[i].addr;
    return 1;
}
uintptr_t kallsyms_lookup(const char *name) {
    if (!name) return 0;
    for (size_t i = 0; i < KALLSYMS_N; i++)
        if (kallsyms_table[i].name[0] == name[0] &&
            kallsyms_table[i].name[1] == name[1]) {
            const char *a = kallsyms_table[i].name, *b = name;
            while (*a && *a == *b) { a++; b++; }
            if (*a == 0 && *b == 0) return kallsyms_table[i].addr;
        }
    return 0;
}
EOF
} >"$out"

info "kallsyms: generated $count exported symbols -> $out"
