#ifndef _LINUX_TIME_H
#define _LINUX_TIME_H

#include <stdint.h>

/* Linux i386 time64 clock syscall timespec (16 bytes, 64-bit seconds). */
struct linux_timespec64 {
    int64_t tv_sec;
    int64_t tv_nsec;
} __attribute__((packed));

/* Linux i386 legacy (32-bit-second) timespec used by the 320 syscall. */
struct linux_timespec32 {
    int32_t tv_sec;
    int32_t tv_nsec;
} __attribute__((packed));

struct linux_itimerspec64 {
    struct linux_timespec64 it_interval;
    struct linux_timespec64 it_value;
} __attribute__((packed));

#define LINUX_UTIME_NOW  0x3fffffff
#define LINUX_UTIME_OMIT 0x3ffffffe

#endif /* _LINUX_TIME_H */
