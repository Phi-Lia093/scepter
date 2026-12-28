#include "timer.h"
#include "irq.h"
#include "io.h"
#include "lapic.h"
#include "driver/char/char.h"
#include "kernel/sched.h"
#include "fs/devfs.h"
#include "lib/printk.h"

#define IRQ0  0  /* Timer IRQ */

/* 8253/8254 Programmable Interval Timer – channel 0 (IRQ0) */
#define PIT_CHANNEL0  0x40   /* channel 0 data port  */
#define PIT_CMD       0x43   /* mode/command register */

/* Command byte: channel 0, lobyte/hibyte access, mode 3 (square wave) */
#define PIT_CMD_INIT  0x36

/* PIT input clock frequency (Hz) */
#define PIT_BASE_HZ   1193182UL

/* =========================================================================
 * Driver state
 * ========================================================================= */

static volatile uint32_t timer_ticks = 0;
static uint32_t timer_hz = 100;

/* Global wait queue for timer sleeps (nanosleep). timer_isr wakes it on
 * every tick; sleeping tasks re-check their deadline and re-sleep. */
wait_queue_head_t timer_wq;

uint32_t timer_get_ticks(void)
{
    return timer_ticks;
}

uint32_t timer_get_hz(void)
{
    return timer_hz;
}

/* Latch and read the free-running timer counter (implementation-defined
 * units).  Used by drivers for short busy-waits while interrupts are off. */
uint16_t timer_read_count(void)
{
    uint16_t v;
    outb(PIT_CMD, 0x00);                  /* latch channel 0 */
    v  = (uint16_t)inb(PIT_CHANNEL0);
    v |= (uint16_t)inb(PIT_CHANNEL0) << 8;
    return v;
}

/* =========================================================================
 * Tick handler body.  PIT IRQ0 and the LAPIC timer (vector 0x20) arrive via
 * the irq0 stub; the HPET timer 1 IRQ8 wrapper re-arms HPET and calls this
 * function.  The stub passes the interrupted CS, so user (0x1B) and kernel
 * (0x08) time can be distinguished.
 * ========================================================================= */

#define USER_CS_SEL 0x1B

void timer_isr(uint32_t cs)
{
    timer_ticks++;
    /* EOI is handled by irq_dispatch() after the handler returns. */

    /* Mix timer-phase jitter into the entropy pool. */
    extern void random_add_entropy(uint32_t bits);
    random_add_entropy(timer_ticks);

    /* CPU-time accounting: charge this tick to the current task.  A tick
     * that hit user code is user time, a tick inside a syscall/IRQ is
     * system time (ITIMER_VIRTUAL/PROF + times()/getrusage depend on it). */
    int in_user = (cs == USER_CS_SEL);
    if (current && current->pid != 0) {
        if (in_user)
            current->uticks++;
        else
            current->sticks++;
    }

    /* Interval timers + CPU-time accounting (SIGALRM/SIGVTALRM/SIGPROF) */
    extern void timer_tick(int in_user);
    timer_tick(in_user);

    /* Auto-silence the PC speaker after a short beep (write() path). */
    extern void pcspk_tick(void);
    pcspk_tick();

    /* Wake nanosleep() waiters every tick (100 Hz) */
    wake_up(&timer_wq);

    /* Wake select()/poll() waiters every tick so their timeouts fire. */
    extern void vfs_poll_wakeup(void);
    vfs_poll_wakeup();

    /* Call scheduler every 10 ticks (100ms at 100Hz) */
    if (timer_ticks % 10 == 0) {
        schedule();
    }
}

/* =========================================================================
 * Scheduler tick source selection: LAPIC timer > HPET timer > PIT
 * ========================================================================= */

static const char *sched_source_name = "PIT";

const char *timer_source_name(void)
{
    return sched_source_name;
}

static int lapic_timer_start(uint8_t vector, uint32_t hz)
{
    uint32_t ccr, counts;
    uint64_t initial;

    if (hz == 0)
        return -1;

    /* Calibrate against a 10 ms monotonic busy-wait with divide-by-16. */
    lapic_write(LAPIC_TIMER_DCR, 0x3);
    lapic_write(LAPIC_LVT_TIMER, LAPIC_LVT_MASKED);
    lapic_write(LAPIC_TIMER_ICR, 0xFFFFFFFFu);
    clock_busy_wait_ns(10000000ULL);
    ccr = lapic_read(LAPIC_TIMER_CCR);
    counts = 0xFFFFFFFFu - ccr;
    if (ccr == 0 || counts < 1000) {
        lapic_write(LAPIC_TIMER_ICR, 0);
        return -1;
    }
    initial = (uint64_t)counts * 100ULL / hz;
    if (initial == 0 || initial > 0xFFFFFFFFULL) {
        lapic_write(LAPIC_TIMER_ICR, 0);
        return -1;
    }

    lapic_write(LAPIC_LVT_TIMER, (uint32_t)vector | LAPIC_LVT_PERIODIC);
    lapic_write(LAPIC_TIMER_ICR, (uint32_t)initial);
    return 0;
}

static void hpet_timer_irq(uint32_t cs)
{
    hpet_sched_timer_rearm();
    timer_isr(cs);
}

void timer_select_sched_source(uint32_t hz)
{
    if (hz == 0)
        hz = timer_hz;

    if (interrupt_get_mode() == INT_MODE_APIC && lapic_is_enabled() &&
        lapic_timer_start(0x20, hz) == 0) {
        interrupt_disable_irq(0);       /* mask the PIT's I/O-APIC route */
        sched_source_name = "LAPIC timer";
        printk("[TICK] scheduler source: LAPIC timer @%u Hz\n", hz);
        return;
    }

    if (hpet_sched_timer_init(hz) == 0) {
        irq_register_named(8, hpet_timer_irq, "hpet");
        interrupt_disable_irq(0);       /* keep the PIT counter, mask IRQ0 */
        sched_source_name = "HPET";
        printk("[TICK] scheduler source: HPET timer 1 (IRQ8) @%u Hz\n", hz);
        return;
    }

    sched_source_name = "PIT";
    printk("[TICK] scheduler source: PIT @%u Hz\n", hz);
}

/* =========================================================================
 * Driver callbacks
 * ========================================================================= */

static int pit_read(int scnd_id)
{
    (void)scnd_id;
    return (char)(timer_ticks & 0xFF);
}

static int pit_write(int scnd_id, char c)
{
    (void)scnd_id;
    (void)c;
    return 0;
}

/* =========================================================================
 * Initialisation – hardware + IRQ setup + driver registration + devfs node
 * ========================================================================= */

void timer_init(uint32_t hz)
{
    timer_hz = hz;
    /* Calculate divisor, clamp to valid range [1, 65535] */
    uint32_t divisor = PIT_BASE_HZ / hz;
    if (divisor == 0)    divisor = 1;
    if (divisor > 65535) divisor = 65535;

    /* Program PIT channel 0: mode 3 (square wave), binary counting */
    outb(PIT_CMD,      PIT_CMD_INIT);
    outb(PIT_CHANNEL0, (uint8_t)(divisor & 0xFF));
    outb(PIT_CHANNEL0, (uint8_t)(divisor >> 8));

    /* Register IRQ0 handler through the generic IRQ dispatcher.
     * irq_init() already installed the IDT gate (vector 32); this just
     * records the handler and unmasks the IRQ on the active controller. */
    irq_register_named(IRQ0, timer_isr, "pit");

    /* Initialize the timer wake-up queue used by nanosleep() */
    init_waitqueue_head(&timer_wq);

    /* Register as char device 1 and add devfs node */
    char_ops_t ops = { .read = pit_read, .write = pit_write, .ioctl = NULL };
    register_char_device(1, &ops);
    devfs_register_device("pit0", DT_CHRDEV, 1, 0);
}