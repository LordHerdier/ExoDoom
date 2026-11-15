#include "pit.h"
#include "io.h"
#include "pic.h"
#include "speaker.h"
#include "hda.h"
#include "usb.h"

static volatile uint32_t ticks = 0;
static uint32_t frequency = 1000;
static volatile uint8_t print_pending = 0;
static volatile uint8_t composite_pending = 0;

void pit_init(uint32_t hz) {
    frequency = hz;
    uint32_t divisor = (1193180 + hz / 2) / hz;

    outb(0x43, 0x36);

    outb(0x40, divisor & 0xFF);
    outb(0x40, (divisor >> 8) & 0xFF);
}

/*
 * ── Timebase ────────────────────────────────────────────────────────────
 *
 * Counting IRQ0s loses time: an edge that arrives while IF is clear is merged
 * with the next, so every interrupts-off stretch longer than a tick period
 * (a syscall's, the compositor's multi-MB framebuffer copy) silently slows the
 * clock, and Doom, whose whole sense of time is this function, slows with it.
 * In QEMU at 250 Hz that loss is nil, but on a laptop whose framebuffer is
 * slow to write it ran the game at about half speed.
 *
 * A CPU with an invariant TSC has a counter that cannot miss anything, so
 * once the PIT has measured its rate (pit_calibrate_tsc()), time is read from
 * it instead. Elapsed TSC is added to the tick-count time at the switch, so the
 * clock never jumps. Without an invariant TSC, or before calibration, the tick
 * count is still the clock.
 */
static uint64_t tsc_per_ms;     /* 0 = counting ticks                      */
static uint64_t tsc_base;       /* TSC at the switch                       */
static uint32_t tsc_base_ms;    /* the clock's reading at the switch       */

static inline uint64_t read_tsc(void) {
    uint32_t lo, hi;
    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static uint32_t tick_ms(void) {
    return (uint64_t)ticks * 1000 / frequency;
}

uint32_t pit_tsc_to_ms(uint64_t tsc_delta, uint64_t per_ms) {
    return per_ms != 0 ? (uint32_t)(tsc_delta / per_ms) : 0;
}

uint32_t kernel_get_ticks_ms() {
    if (tsc_per_ms != 0) {
        return tsc_base_ms + pit_tsc_to_ms(read_tsc() - tsc_base, tsc_per_ms);
    }
    return tick_ms();
}

int pit_tsc_invariant(void) {
    uint32_t a, b, c, d;
    __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000000u), "c"(0));
    if (a < 0x80000007u) {
        return 0;
    }
    __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000007u), "c"(0));
    return (d >> 8) & 1u;
}

uint64_t pit_measure_tsc_per_ms(uint32_t window_ticks) {
    if (window_ticks == 0) {
        return 0;
    }
    /* Start on an edge, so the window is whole tick periods. hlt rather than a
     * spin: nothing else runs, so no edge can be lost while measuring. */
    uint32_t t = ticks;
    while (ticks == t) {
        __asm__ volatile ("hlt");
    }
    uint32_t k0 = ticks;
    uint64_t c0 = read_tsc();
    while ((uint32_t)(ticks - k0) < window_ticks) {
        __asm__ volatile ("hlt");
    }
    uint64_t c1 = read_tsc();
    uint32_t n = ticks - k0;

    uint64_t per_ms = (c1 - c0) * frequency / (1000ull * n);
    /* 100 MHz .. 10 GHz: anything else is a broken measurement, not a CPU. */
    if (per_ms < 100000ull || per_ms > 10000000ull) {
        return 0;
    }
    return per_ms;
}

uint32_t pit_calibrate_tsc(void) {
    if (tsc_per_ms != 0) {
        return (uint32_t)tsc_per_ms;
    }
    if (!pit_tsc_invariant()) {
        return 0;
    }
    /* 50 ms whatever the PIT rate: long enough that a few microseconds of
     * interrupt latency at either end is 0.01%. */
    uint32_t window = frequency / 20u;
    uint64_t per_ms = pit_measure_tsc_per_ms(window != 0 ? window : 1u);
    if (per_ms == 0) {
        return 0;
    }

    uint64_t flags;
    __asm__ volatile ("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    tsc_base_ms = tick_ms();
    tsc_base = read_tsc();
    tsc_per_ms = per_ms;
    if (flags & (1u << 9)) {
        __asm__ volatile ("sti");
    }
    return (uint32_t)per_ms;
}

uint32_t pit_tsc_khz(void) {
    return (uint32_t)tsc_per_ms;
}

#ifdef TESTING
static volatile uint64_t irq0_last_rsp = 0;

uint64_t pit_irq0_last_rsp(void) {
    return irq0_last_rsp;
}

void pit_irq0_reset_last_rsp(void) {
    irq0_last_rsp = 0;
}
#endif

void irq0_handler() {
    ticks++;

    /* SCRUM-98: end a timed PC speaker tone once its duration is up. This is
     * what makes speaker_tone() -- and so exo_sound_tone -- non-blocking. */
    speaker_tick(kernel_get_ticks_ms());

    /* SCRUM-210: the same deadline service for the HDA output stream. A
     * no-op until hda_init() has brought a controller up, and cheap either
     * way -- it reads two static flags before touching any register. */
    hda_tick(kernel_get_ticks_ms());

    /* SCRUM-198: the USB controllers run with USBINTR = 0 and are polled
     * here instead of wired to their INTx line, which they share with HDA
     * (docs/drivers/usb.md section 3). Checks and re-arms interrupt-IN TDs
     * only; a no-op until usb_init() has finished. */
    usb_poll();

#ifdef TESTING
    /* This function's own stack frame sits wherever the CPU switched RSP to
     * on entry -- TSS.RSP0's stack if the interrupt was taken at CPL 3,
     * unchanged if it was already at CPL 0. __builtin_frame_address(0) reads
     * it without any hand-written asm offset math into the interrupt frame
     * isr.s's irq0_stub built. */
    irq0_last_rsp = (uint64_t)(uintptr_t)__builtin_frame_address(0);
#endif

    if (ticks % frequency == 0) {
        print_pending = 1;
    }

    /* SCRUM-112 / SCRUM-181: the running context's virtual framebuffer needs
     * compositing onto the real one at ~60 Hz rather than every tick -- it's
     * a several-hundred-KB to multi-MB memcpy (src/fb_compositor.c), and
     * nothing needs it more often than the eye can tell. That memcpy used to
     * run right here, inside irq0_handler(), which held IF hardware-cleared
     * for the whole copy -- a much longer interrupts-off window than
     * anything else in the kernel does synchronously, risking delayed IRQ1
     * (keyboard) servicing and PIT jitter. Setting a flag here instead and
     * letting fb_compositor_service() (src/fb_compositor.c) consume it from
     * syscall-dispatch context -- IF stays off for that copy too (see that
     * function's own comment for why re-enabling it would race
     * context_switch_request()), but it's the syscall's IF=0 window rather
     * than the timer ISR's -- gets the memcpy out from under this ISR
     * entirely. Just a flag
     * write, so unlike the old direct call this needs no #ifndef TESTING
     * guard: the framebuffer/fb_binding/fb_shadow init state that guard
     * protected against only matters to the consumer, not to setting a
     * uint8_t. */
    uint32_t composite_period = (frequency >= 60) ? frequency / 60 : 1;
    if (ticks % composite_period == 0) {
        composite_pending = 1;
    }

    pic_send_EOI(0);
}

uint8_t pit_take_print_pending() {
    if (!print_pending) return 0;

    print_pending = 0;
    return 1;
}

uint8_t pit_take_composite_pending() {
    if (!composite_pending) return 0;

    composite_pending = 0;
    return 1;
}
