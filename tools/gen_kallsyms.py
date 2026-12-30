#!/usr/bin/env python3
"""Generate the kernel's KALLSYMS table source from the linked kernel ELF.

Usage:
    python tools/gen_kallsyms.py --nm build/kernel/kernel.elf.nm \
        --out build/kallsyms_data.c

The generated C file references each exported symbol directly (e.g. `&printk`)
so the linker resolves the final addresses; it is compiled into the kernel.
Only global function/data symbols in the kernel text/data are exported, and
internal/module symbols are filtered out so the table stays modest.
"""
from __future__ import annotations

import argparse
import re
from pathlib import Path

INTERNAL = re.compile(
    r"^(kallsyms_|kmod_|__kallsyms|_start|\.|KERNEL_VMA$)")
SKIP_PREFIX = ("__cxa", "__stack", "__udiv", "__umod", "__div")
SKIP = {"__bss_start", "__bss_end", "kernel_end", "boot_page_directory",
        "boot_pae_pdpt", "boot_page_tables", "boot_stack_guard",
        "kernel_page_table", "boot_console", "boot_root_spec", "g_cpu_info",
        "g_boot_info", "sys_utsname", "kernel_task", "current"}


def parse_nm(text: str):
    out = []
    for line in text.splitlines():
        parts = line.split()
        if len(parts) != 3:
            continue
        addr, kind, name = parts
        if kind not in ("T", "t", "D", "d", "R", "r", "B", "b"):
            continue
        if kind in ("t", "d", "r", "b"):
            # only export global (uppercase) functions/data
            continue
        if INTERNAL.match(name) or name.startswith(SKIP_PREFIX):
            continue
        if name in SKIP or name.startswith("."):
            continue
        if not re.match(r"^[A-Za-z_][A-Za-z0-9_]*$", name):
            continue
        out.append(name)
    return out


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--nm", type=Path, required=True)
    ap.add_argument("--out", type=Path, required=True)
    args = ap.parse_args()

    names = []
    if args.nm.exists():
        names = parse_nm(args.nm.read_text(errors="ignore"))
    names = sorted(set(names))
    # Keep the table bounded; the generator sorts and caps.
    if len(names) > 700:
        names = names[:700]

    lines = [
        "/* Auto-generated KALLSYMS table (do not edit). */",
        "#include \"kernel/kallsyms.h\"",
        "extern uintptr_t kallsyms_lookup(const char *name);",
        "struct kallsyms_ent { const char *name; uintptr_t addr; };",
    ]
    for n in names:
        lines.append(f"extern char {n}[];")
    lines += [
        "static const struct kallsyms_ent kallsyms_table[] = {",
    ]
    for n in names:
        lines.append(f'    {{ "{n}", (uintptr_t){n} }},')
    lines += [
        "};",
        "#define KALLSYMS_N (sizeof(kallsyms_table)/sizeof(kallsyms_table[0]))",
        "size_t kallsyms_count(void) { return KALLSYMS_N; }",
        "int kallsyms_at(size_t i, const char **name, uintptr_t *addr) {",
        "    if (i >= KALLSYMS_N) return 0;",
        "    if (name) *name = kallsyms_table[i].name;",
        "    if (addr) *addr = kallsyms_table[i].addr;",
        "    return 1;",
        "}",
        "uintptr_t kallsyms_lookup(const char *name) {",
        "    if (!name) return 0;",
        "    for (size_t i = 0; i < KALLSYMS_N; i++)",
        "        if (kallsyms_table[i].name[0] == name[0] &&",
        "            kallsyms_table[i].name[1] == name[1]) {",
        "            const char *a = kallsyms_table[i].name, *b = name;",
        "            while (*a && *a == *b) { a++; b++; }",
        "            if (*a == 0 && *b == 0) return kallsyms_table[i].addr;",
        "        }",
        "    return 0;",
        "}",
    ]
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text("\n".join(lines) + "\n")
    print(f"[kallsyms] generated {len(names)} exported symbols -> {args.out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
