#ifndef KERNEL_TIMEX_H
#define KERNEL_TIMEX_H

#include <stdint.h>
#include "linux/time.h"

/* Linux i386 legacy struct timex (128 bytes). */
struct kernel_timex {
    uint32_t modes;
    int32_t  offset, freq, maxerror, esterror;
    int32_t  status;
    int32_t  constant, precision, tolerance;
    struct { int32_t tv_sec, tv_usec; } time;
    int32_t  tick, ppsfreq, jitter;
    int32_t  shift;
    int32_t  stabil, jitcnt, calcnt, errcnt, stbcnt;
    int32_t  tai;
    uint8_t  pad[44];
} __attribute__((packed));

/* Linux i386 time64 struct timex (208 bytes), matching the layout used by
 * musl/glibc for clock_adjtime64(2). */
struct kernel_timex64 {
    uint32_t modes;
    uint32_t _pad0;
    int64_t  offset, freq, maxerror, esterror;
    int32_t  status;
    int32_t  _pad1;
    int64_t  constant, precision, tolerance;
    int64_t  time_sec, time_usec;
    int64_t  tick, ppsfreq, jitter;
    int32_t  shift;
    int32_t  _pad2;
    int64_t  stabil, jitcnt, calcnt, errcnt, stbcnt;
    int32_t  tai;
    int32_t  _padding[11];
} __attribute__((packed));

/* Linux timex mode/status values (i386 UAPI). */
#define ADJ_OFFSET            0x0001
#define ADJ_FREQUENCY         0x0002
#define ADJ_MAXERROR          0x0004
#define ADJ_ESTERROR          0x0008
#define ADJ_STATUS            0x0010
#define ADJ_TIMECONST         0x0020
#define ADJ_TAI               0x0080
#define ADJ_SETOFFSET         0x0100
#define ADJ_MICRO             0x1000
#define ADJ_NANO              0x2000
#define ADJ_TICK              0x4000
#define ADJ_OFFSET_SINGLESHOT 0x8001
#define ADJ_OFFSET_SS_READ    0xa001

#define STA_PLL       0x0001
#define STA_PPSFREQ   0x0002
#define STA_PPSTIME   0x0004
#define STA_FLL       0x0008
#define STA_INS       0x0010
#define STA_DEL       0x0020
#define STA_UNSYNC    0x0040
#define STA_FREQHOLD  0x0080
#define STA_PPSSIGNAL 0x0100
#define STA_PPSJITTER 0x0200
#define STA_PPSWANDER 0x0400
#define STA_PPSERROR  0x0800
#define STA_CLOCKERR  0x1000
#define STA_NANO      0x2000
#define STA_MODE      0x4000
#define STA_CLK       0x8000
#define STA_RONLY     (STA_PPSSIGNAL | STA_PPSJITTER | STA_PPSWANDER | \
                       STA_PPSERROR | STA_CLOCKERR | STA_NANO | STA_MODE | STA_CLK)

#define TIME_OK    0
#define TIME_INS   1
#define TIME_DEL   2
#define TIME_OOP   3
#define TIME_WAIT  4
#define TIME_ERROR 5

int clock_adjtimex(struct kernel_timex *tx);
int clock_adjtimex64(struct kernel_timex64 *tx);

#endif
