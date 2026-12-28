#ifndef _LINUX_MMAN_H
#define _LINUX_MMAN_H

/* Linux i386 mmap/mprotect constants. */

#define LINUX_PROT_NONE   0x0
#define LINUX_PROT_READ   0x1
#define LINUX_PROT_WRITE  0x2
#define LINUX_PROT_EXEC   0x4

#define LINUX_MAP_SHARED        0x00000001
#define LINUX_MAP_PRIVATE       0x00000002
#define LINUX_MAP_FIXED         0x00000010
#define LINUX_MAP_ANONYMOUS     0x00000020
#define LINUX_MAP_GROWSDOWN     0x00000100
#define LINUX_MAP_LOCKED        0x00002000
#define LINUX_MAP_NORESERVE     0x00004000
#define LINUX_MAP_POPULATE      0x00008000
#define LINUX_MAP_STACK         0x00020000
#define LINUX_MAP_FIXED_NOREPLACE 0x00100000

/* mlockall() flags. */
#define LINUX_MCL_CURRENT  1
#define LINUX_MCL_FUTURE   2
#define LINUX_MCL_ONFAULT  4

#endif /* _LINUX_MMAN_H */
