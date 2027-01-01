#!/usr/bin/env python3
"""Audit Linux 2.6.32 i386 UAPI syscall names against include/kernel/syscall.h.
Prints counts and writes /tmp lists (optional); no build is performed."""
import re
from pathlib import Path
root = Path(__file__).resolve().parent.parent
u = (root/'third_party/linux-uapi/asm/unistd_32.h').read_text()
defs = {}
syscalls = {}
for m in re.finditer(r'#define\s+__NR_([A-Za-z0-9_]+)\s+([^\n/]+)', u):
    name, expr = m.group(1), m.group(2).strip()
    env = {('__NR_' + k): int(v) for k, v in defs.items()}
    env['__NR_Linux'] = 0
    try:
        val = eval(re.sub(r'__NR_[A-Za-z0-9_]+', lambda mo: str(env.get(mo.group(0), 0)), expr), {'__builtins__': {}}, {})
    except Exception:
        continue
    defs[name] = str(val)
    syscalls[int(val)] = name
h = (root/'include/kernel/syscall.h').read_text()
impl = {}
for m in re.finditer(r'#define\s+SYS_([A-Za-z0-9_]+)\s+(\d+)', h):
    impl[int(m.group(2))] = m.group(1).lower()
common = sorted(set(impl) & set(syscalls))
missing = sorted(set(syscalls) - set(impl))
newer = sorted(set(impl) - set(syscalls))
print(f'Linux 2.6.32 UAPI syscall names: {len(syscalls)}')
print(f'Implemented common: {len(common)}; missing: {len(missing)}; post-baseline extensions: {len(newer)}; total handler entries: {len(impl)}')
print('missing:', ', '.join(f'{n} {syscalls[n]}' for n in missing))
print('newer-only:', ', '.join(f'{n} {impl[n]}' for n in newer))
Path('/tmp/uapi32_common.txt').write_text(', '.join(f'{n} {syscalls[n]}' for n in common))
Path('/tmp/uapi32_missing.txt').write_text(', '.join(f'{n} {syscalls[n]}' for n in missing))
Path('/tmp/uapi32_newer.txt').write_text(', '.join(f'{n} {impl[n]}' for n in newer))
