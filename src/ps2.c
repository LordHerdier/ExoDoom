#include "ps2.h"
#include "kbd_ring.h"
#include "io.h"
#include "serial.h"
#include "pic.h"
#include "context.h"
#include "hda.h"

#define PS2_DATA_PORT   0x60
#define PS2_STATUS_PORT 0x64

/* Status register (port 0x64) bits */
#define PS2_STATUS_OBF  0x01   /* output buffer full — a byte is waiting  */
#define PS2_STATUS_AUX  0x20   /* byte came from the auxiliary (mouse) port */

/* Upper bound on bytes consumed per IRQ1.  The controller's buffer holds far
 * fewer than this; the limit only exists so a wedged controller that reports
 * OBF forever cannot spin the interrupt handler indefinitely. */
#define PS2_IRQ_DRAIN_MAX 32u

/* Upper bound on the polled-read spin (see ps2_read_scancode). */
#define PS2_POLL_SPINS 100000u

/* Upper bound on bytes drained by kbd_init.  Deliberately far larger than
 * PS2_IRQ_DRAIN_MAX: the two loops guard different hazards.  The IRQ cap keeps
 * a wedged controller from spinning in interrupt context, but kbd_init runs in
 * ordinary context before sti, where there is no spin hazard — and stopping
 * early there leaves OBF set, which is exactly the wedge the drain exists to
 * prevent.  This bound is a last-resort guard against a controller that reports
 * OBF forever, not a limit on how much stale input we are willing to clear. */
#define PS2_INIT_DRAIN_MAX 100000u

static bool ps2_extended = false;
static uint8_t ps2_skip = 0;      /* bytes of a sequence left to discard */

static kbd_ring_t kbd_queue;
static volatile uint8_t modifier_state = 0;

/* Bytes the IRQ path discarded because the controller tagged them AUX.  Bit 5
 * of the status register only means "from the mouse port" on a dual-channel
 * controller; elsewhere it is a transmit-timeout flag, so a discarded byte may
 * have been a real keystroke.  Counting them keeps that loss visible instead
 * of silent — a ring overflow is already reported, and this must be too. */
static volatile uint32_t kbd_aux_bytes = 0;

/* Times ps2_irq1_handler exhausted PS2_IRQ_DRAIN_MAX with OBF still set.  The
 * handler has to stop somewhere, but leaving OBF set means no further edge is
 * generated and the keyboard is wedged from that point on, so the event must
 * not be silent. */
static volatile uint32_t kbd_irq_overruns = 0;

/* Counters already announced by kbd_service.  Consumer-owned, so the producer
 * never has to write either counter back down. */
static uint32_t kbd_reported_drops = 0;
static uint32_t kbd_reported_aux = 0;
static uint32_t kbd_reported_overruns = 0;

/*
 * ps2_read_scancode — Polled read of one byte from the keyboard data port.
 *
 * Only for use before IRQ1 is wired up.  The spin is bounded so a keyboard
 * that never produces a byte cannot hang the caller; on timeout the data port
 * is read anyway and returns whatever the controller last latched.  The IRQ
 * path does not use this — see ps2_irq1_handler.
 */
uint8_t ps2_read_scancode(void) {
    for (uint32_t spins = 0; spins < PS2_POLL_SPINS; spins++) {
        if (inb(PS2_STATUS_PORT) & PS2_STATUS_OBF)
            break;
    }
    return inb(PS2_DATA_PORT);
}

void ps2_print_scancode(uint8_t scancode) {
    char buffer[32];
    const char hex_digits[] = "0123456789ABCDEF";

    buffer[0] = 'P';
    buffer[1] = 'S';
    buffer[2] = '/';
    buffer[3] = '2';
    buffer[4] = ' ';
    buffer[5] = 'S';
    buffer[6] = 'c';
    buffer[7] = 'a';
    buffer[8] = 'n';
    buffer[9] = 'c';
    buffer[10] = 'o';
    buffer[11] = 'd';
    buffer[12] = 'e';
    buffer[13] = ':';
    buffer[14] = ' ';
    buffer[15] = '0';
    buffer[16] = 'x';
    buffer[17] = hex_digits[(scancode >> 4) & 0xF];
    buffer[18] = hex_digits[scancode & 0xF];
    buffer[19] = '\n';
    buffer[20] = '\0';

    serial_print(buffer);
}

static ps2_key_t ps2_translate_scancode(uint8_t scancode) {
    if (ps2_extended) {
        switch (scancode) {
            case 0x48: return KEY_UP;
            case 0x50: return KEY_DOWN;
            case 0x4B: return KEY_LEFT;
            case 0x4D: return KEY_RIGHT;
            case 0x1D: return KEY_CTRL;
            case 0x38: return KEY_ALT;
            default:   return KEY_UNKNOWN;
        }
    }

    switch (scancode) {
        case 0x1E: return KEY_A;
        case 0x30: return KEY_B;
        case 0x2E: return KEY_C;
        case 0x20: return KEY_D;
        case 0x12: return KEY_E;
        case 0x21: return KEY_F;
        case 0x22: return KEY_G;
        case 0x23: return KEY_H;
        case 0x17: return KEY_I;
        case 0x24: return KEY_J;
        case 0x25: return KEY_K;
        case 0x26: return KEY_L;
        case 0x32: return KEY_M;
        case 0x31: return KEY_N;
        case 0x18: return KEY_O;
        case 0x19: return KEY_P;
        case 0x10: return KEY_Q;
        case 0x13: return KEY_R;
        case 0x1F: return KEY_S;
        case 0x14: return KEY_T;
        case 0x16: return KEY_U;
        case 0x2F: return KEY_V;
        case 0x11: return KEY_W;
        case 0x2D: return KEY_X;
        case 0x15: return KEY_Y;
        case 0x2C: return KEY_Z;
        case 0x2A: return KEY_SHIFT_LEFT;
        case 0x36: return KEY_SHIFT_RIGHT;
        case 0x1D: return KEY_CTRL;
        case 0x38: return KEY_ALT;
        case 0x39: return KEY_SPACE;
        case 0x0E: return KEY_BACKSPACE;
        case 0x0F: return KEY_TAB;
        case 0x1C: return KEY_ENTER;
        case 0x01: return KEY_ESC;
        case 0x3B: return KEY_F1;
        case 0x3C: return KEY_F2;
        case 0x3D: return KEY_F3;
        case 0x3E: return KEY_F4;
        case 0x3F: return KEY_F5;
        case 0x40: return KEY_F6;
        case 0x41: return KEY_F7;
        case 0x42: return KEY_F8;
        case 0x43: return KEY_F9;
        case 0x44: return KEY_F10;
        case 0x57: return KEY_F11;
        case 0x58: return KEY_F12;
        case 0x02: return KEY_1;
        case 0x03: return KEY_2;
        case 0x04: return KEY_3;
        case 0x05: return KEY_4;
        case 0x06: return KEY_5;
        case 0x07: return KEY_6;
        case 0x08: return KEY_7;
        case 0x09: return KEY_8;
        case 0x0A: return KEY_9;
        case 0x0B: return KEY_0;
        case 0x0C: return KEY_MINUS;
        case 0x0D: return KEY_EQUALS;
        case 0x33: return KEY_COMMA;
        case 0x34: return KEY_PERIOD;
        case 0x35: return KEY_SLASH;
        case 0x27: return KEY_SEMICOLON;
        default:    return KEY_UNKNOWN;
    }
}

static const char* ps2_key_name(ps2_key_t key) {
    switch (key) {
        case KEY_A: return "KEY_A";
        case KEY_B: return "KEY_B";
        case KEY_C: return "KEY_C";
        case KEY_D: return "KEY_D";
        case KEY_E: return "KEY_E";
        case KEY_F: return "KEY_F";
        case KEY_G: return "KEY_G";
        case KEY_H: return "KEY_H";
        case KEY_I: return "KEY_I";
        case KEY_J: return "KEY_J";
        case KEY_K: return "KEY_K";
        case KEY_L: return "KEY_L";
        case KEY_M: return "KEY_M";
        case KEY_N: return "KEY_N";
        case KEY_O: return "KEY_O";
        case KEY_P: return "KEY_P";
        case KEY_Q: return "KEY_Q";
        case KEY_R: return "KEY_R";
        case KEY_S: return "KEY_S";
        case KEY_T: return "KEY_T";
        case KEY_U: return "KEY_U";
        case KEY_V: return "KEY_V";
        case KEY_W: return "KEY_W";
        case KEY_X: return "KEY_X";
        case KEY_Y: return "KEY_Y";
        case KEY_Z: return "KEY_Z";
        case KEY_SHIFT_LEFT:  return "KEY_SHIFT_LEFT";
        case KEY_SHIFT_RIGHT: return "KEY_SHIFT_RIGHT";
        case KEY_CTRL:        return "KEY_CTRL";
        case KEY_ALT:         return "KEY_ALT";
        case KEY_UP:          return "KEY_UP";
        case KEY_DOWN:        return "KEY_DOWN";
        case KEY_LEFT:        return "KEY_LEFT";
        case KEY_RIGHT:       return "KEY_RIGHT";
        case KEY_ENTER:       return "KEY_ENTER";
        case KEY_SPACE:       return "KEY_SPACE";
        case KEY_BACKSPACE:   return "KEY_BACKSPACE";
        case KEY_TAB:         return "KEY_TAB";
        case KEY_ESC:         return "KEY_ESC";
        case KEY_F1:          return "KEY_F1";
        case KEY_F2:          return "KEY_F2";
        case KEY_F3:          return "KEY_F3";
        case KEY_F4:          return "KEY_F4";
        case KEY_F5:          return "KEY_F5";
        case KEY_F6:          return "KEY_F6";
        case KEY_F7:          return "KEY_F7";
        case KEY_F8:          return "KEY_F8";
        case KEY_F9:          return "KEY_F9";
        case KEY_F10:         return "KEY_F10";
        case KEY_F11:         return "KEY_F11";
        case KEY_F12:         return "KEY_F12";
        case KEY_0:           return "KEY_0";
        case KEY_1:           return "KEY_1";
        case KEY_2:           return "KEY_2";
        case KEY_3:           return "KEY_3";
        case KEY_4:           return "KEY_4";
        case KEY_5:           return "KEY_5";
        case KEY_6:           return "KEY_6";
        case KEY_7:           return "KEY_7";
        case KEY_8:           return "KEY_8";
        case KEY_9:           return "KEY_9";
        case KEY_MINUS:       return "KEY_MINUS";
        case KEY_EQUALS:      return "KEY_EQUALS";
        case KEY_COMMA:       return "KEY_COMMA";
        case KEY_PERIOD:      return "KEY_PERIOD";
        case KEY_SLASH:       return "KEY_SLASH";
        case KEY_SEMICOLON:   return "KEY_SEMICOLON";
        default:              return "KEY_UNKNOWN";
    }
}

/* Right Ctrl and right Alt arrive as E0-prefixed copies of the left keys, so
 * the extended flag is what separates MOD_RCTRL/MOD_RALT from their left
 * counterparts. */
static void update_modifier_state(ps2_key_t key, bool pressed, bool extended) {
    uint8_t bit;

    switch (key) {
        case KEY_SHIFT_LEFT:  bit = MOD_LSHIFT; break;
        case KEY_SHIFT_RIGHT: bit = MOD_RSHIFT; break;
        case KEY_CTRL:        bit = extended ? MOD_RCTRL : MOD_LCTRL; break;
        case KEY_ALT:         bit = extended ? MOD_RALT  : MOD_LALT;  break;
        default:              return;
    }

    modifier_state = pressed ? (uint8_t)(modifier_state | bit)
                             : (uint8_t)(modifier_state & (uint8_t)~bit);
}

void kbd_init(void) {
    kbd_reset();

    /* Drain anything the 8042 already latched before IRQ1 was wired up.
     *
     * IRQ1 is edge triggered and the controller will not transfer a new byte
     * while OBF is set, so a scancode left in the data port — a key tapped
     * during the GRUB handoff, or while the mmap and framebuffer banners were
     * printing — suppresses every future edge and leaves the keyboard dead for
     * the rest of the boot.  pic_remap does not rescue us: its ICW1_INIT
     * clears the IRR, so a latched pending IRQ1 is discarded rather than
     * delivered.  Reading the byte out is what re-arms the edge.
     *
     * On a normal boot, kernel_main enables interrupts only after this
     * returns, so the drain cannot race the handler -- and IRQ1 itself stays
     * masked at the PIC until pic_unmask_irq(1) runs right after this call
     * (src/pic.c), so it cannot race even that early. This is normal-boot-tail
     * code and never runs in a TESTING build at all (SCRUM-172): a test boot
     * enables interrupts for other reasons -- see test_syscall_pit_k.c -- but
     * IRQ1 stays masked for the whole run regardless, since nothing there
     * calls kbd_init() or pic_unmask_irq(1). */
    unsigned i;

    for (i = 0; i < PS2_INIT_DRAIN_MAX; i++) {
        if (!(inb(PS2_STATUS_PORT) & PS2_STATUS_OBF))
            break;
        (void)inb(PS2_DATA_PORT);
    }

    /* Only a buffer that is *still* full means the keyboard is wedged, so
     * re-read the status port rather than inferring it from the counter:
     * draining exactly PS2_INIT_DRAIN_MAX bytes and then going empty is a
     * healthy controller, and claiming "IRQ1 will not fire" there would be a
     * hard, wrong assertion.  Serial is up by now (kernel_main initialises it
     * long before this), so a genuine wedge is reported rather than booting to
     * a silently dead keyboard. */
    if (i == PS2_INIT_DRAIN_MAX && (inb(PS2_STATUS_PORT) & PS2_STATUS_OBF))
        serial_print("kbd: output buffer still full after init drain; "
                     "IRQ1 will not fire\n");
}

void kbd_reset(void) {
    kbd_ring_init(&kbd_queue);

    ps2_extended = false;
    ps2_skip = 0;
    modifier_state = 0;
    kbd_aux_bytes = 0;
    kbd_irq_overruns = 0;
    kbd_reported_drops = 0;
    kbd_reported_aux = 0;
    kbd_reported_overruns = 0;
}

/* Queues an event exactly as given.  The modifier field is the caller's: the
 * decoder stamps the live state before calling, and a synthetic event injected
 * from elsewhere (a test, or the SCRUM-39 replay path) keeps the modifiers it
 * was built with.  Note the ring is single-producer — callers outside the IRQ1
 * path must ensure IRQ1 cannot run concurrently. */
void kbd_enqueue(kbd_event_t event) {
    kbd_ring_push(&kbd_queue, event);
}

int kbd_dequeue(kbd_event_t *out) {
    return kbd_ring_pop(&kbd_queue, out);
}

int exo_kbd_poll(kbd_event_t *event_out) {
    if (!event_out) return 0;
    return kbd_dequeue(event_out);
}

uint16_t kbd_pending(void) {
    return kbd_ring_count(&kbd_queue);
}

uint32_t kbd_dropped_count(void) {
    return kbd_ring_dropped(&kbd_queue);
}

uint32_t kbd_aux_count(void) {
    return kbd_aux_bytes;
}

uint32_t kbd_irq_overrun_count(void) {
    return kbd_irq_overruns;
}

uint8_t ps2_get_modifier_state(void) {
    return modifier_state;
}

/*
 * ps2_process_scancode — Decode one byte of the scancode stream.
 *
 * Runs in interrupt context, so it does no serial I/O: at 38400 baud a single
 * logged keystroke costs milliseconds, long enough for the next scancodes to
 * pile up behind it.  Logging happens in kbd_service on the consumer side.
 */
void ps2_process_scancode(uint8_t scancode) {
    /* Pause/Break sends E1 1D 45 E1 9D C5 and has no meaningful key event.
     * Swallow the two bytes after each E1 so 1D is not decoded as Ctrl. */
    if (ps2_skip) {
        ps2_skip--;
        return;
    }

    if (scancode == 0xE1) {
        ps2_skip = 2;
        return;
    }

    if (scancode == 0xE0) {
        ps2_extended = true;
        return;
    }

    /* Controller and keyboard response bytes share the data port with
     * scancodes and must not reach the decoder: the unconditional bit 7 mask
     * below would turn them into key events.  Nothing in this driver sends
     * commands today, so they can only arrive spontaneously — a hot-plug or a
     * self-test.  Only an *unprefixed* byte can be a response; E0 AA is a
     * keyboard's "fake shift" around an extended key, not a BAT result. */
    if (!ps2_extended) {
        switch (scancode) {
            case 0xFA:      /* ACK                                     */
            case 0xFE:      /* resend                                  */
            case 0xEE:      /* echo                                    */
            case 0xFF:      /* error / detection error                 */
            case 0x00:      /* buffer overrun                          */
                /* These mask to unmapped codes and would be dropped anyway;
                 * naming them keeps that a decision rather than a coincidence
                 * that the next table entry could quietly undo. */
                return;

            case 0xAA:
                /* BAT completion (self-test passed).  0xAA is also the Left
                 * Shift break code, and in isolation the two are genuinely
                 * indistinguishable — so decode it as a release only when
                 * Left Shift is actually down.  Otherwise it is BAT, or a
                 * release with no matching press, and letting it through
                 * would clear a modifier that was never set and hand
                 * exo_kbd_poll a phantom release event. */
                if (!(modifier_state & MOD_LSHIFT))
                    return;
                break;

            default:
                break;
        }
    }

    /* No 0xF0 break-prefix branch here on purpose.  The controller hands us
     * translated set 1, where 0xF0 is not a prefix but an ordinary break code
     * (the release of 0x70, kana on JP 106/109 keyboards).  Treating it as a
     * set 2 prefix inverted the *next* key's event every time kana was tapped.
     * Supporting real set 2 needs more than a prefix flag anyway — the bit 7
     * mask below corrupts set 2 codes >= 0x80 (F7 is 0x83 -> 0x03) and the
     * translation table is set 1 — so it belongs behind an explicit set 2
     * mode, not here. */

    /* Set 1 marks a release with bit 7, on extended keys too: the up arrow
     * makes E0 48 and breaks E0 C8.  Masking the bit off unconditionally is
     * what lets release events reach the queue for extended keys. */
    bool release = (scancode & 0x80) != 0;
    uint8_t code = (uint8_t)(scancode & 0x7F);

    /* A laptop's volume keys (set 1: E0 30 up, E0 2E down, E0 20 mute) have no
     * OS to answer them, so they turn the codec's amps directly and are not
     * queued: no program has a use for them. Holding one repeats the make
     * code, which steps again, as an OS would. */
    if (ps2_extended && (code == 0x30 || code == 0x2E || code == 0x20)) {
        ps2_extended = false;
        if (!release) {
            if (code == 0x20) {
                hda_volume_mute_toggle();
            } else {
                hda_volume_step(code == 0x30);
            }
        }
        return;
    }

    ps2_key_t key = ps2_translate_scancode(code);
    bool extended = ps2_extended;
    ps2_extended = false;

    if (key == KEY_UNKNOWN)
        return;

    bool pressed = !release;

    update_modifier_state(key, pressed, extended);

    /* Ctrl+Tab: the LibOS switch hotkey (SCRUM-111). Swallowed here rather
     * than queued -- whichever context ends up foreground must not also see
     * this as a literal keystroke. context_next_ready()/context_switch_
     * request() are the exact same round-robin switch exo_yield already
     * uses (src/syscall_yield.c's sys_yield(), including its
     * PAGE_OWNER_FREE no-op check for "nothing else is READY"); calling
     * them straight from the IRQ1 path mirrors how irq0_handler() used to
     * call fb_compositor_tick() directly (src/pit.c) -- as of SCRUM-181
     * irq0_handler() only sets a flag there, and the actual copy runs from
     * fb_compositor_service() in syscall-dispatch context instead, but this
     * IRQ1 path still calls straight into context.c the same direct way.
     * The actual CR3/register swap is deferred to the current context's next syscall
     * (src/syscall_entry.s's epilogue), not immediate -- see
     * docs/syscall_spec.md §3.5's SCRUM-111 note.
     *
     * context_switch_pending guard: every other caller of context_switch_
     * request() (exo_yield, exo_exit, the wadview launcher) is itself a
     * syscall handler, so its request is always consumed by that same
     * syscall's own epilogue before anything else can run -- there was
     * never a window for a second request to land on top of an unconsumed
     * one. This IRQ path is the first caller that can arm a switch and then
     * leave it pending for a real stretch of guest execution (until the
     * running context's next syscall), so a second Ctrl+Tab -- or a key
     * repeat -- in that window must not overwrite context_switch_out_regs/
     * _in_regs/_in_pml4 out from under the first, still-unconsumed request.
     * Simplest safe answer: drop it: the first request will land on the
     * very next syscall regardless. */
    if (pressed && key == KEY_TAB &&
        (modifier_state & (MOD_LCTRL | MOD_RCTRL))) {
        if (!context_switch_pending) {
            page_owner_t next = context_next_ready(context_current());
            if (next != PAGE_OWNER_FREE)
                context_switch_request(next);
        }
        return;
    }

    kbd_event_t ev = {
        .pressed   = pressed ? 1 : 0,
        .key       = (uint8_t)key,
        .modifiers = modifier_state,
    };
    kbd_enqueue(ev);
}

/*
 * ps2_irq1_handler — IRQ1 entry point.
 *
 * Drains every byte the controller has buffered rather than reading one.
 * IRQ1 is edge triggered: bytes left behind are not re-announced, so under
 * rapid typing a one-byte-per-interrupt handler falls permanently behind and
 * loses keys.
 */
void ps2_irq1_handler(void) {
    unsigned i;

    for (i = 0; i < PS2_IRQ_DRAIN_MAX; i++) {
        uint8_t status = inb(PS2_STATUS_PORT);

        if (!(status & PS2_STATUS_OBF))
            break;

        uint8_t data = inb(PS2_DATA_PORT);

        /* Keyboard and mouse share port 0x60; a byte tagged AUX belongs to
         * IRQ12 and must not be fed to the scancode decoder.  Bit 5 carries
         * that meaning only on a dual-channel controller, so count what we
         * discard: on a controller where the bit is really transmit-timeout,
         * this is a lost keystroke and kbd_service will say so. */
        if (status & PS2_STATUS_AUX) {
            kbd_aux_bytes++;
            continue;
        }

        ps2_process_scancode(data);
    }

    /* Count only a real wedge: the bound ran out *and* the buffer is still
     * full, so no further edge will be generated.  Exhausting the counter on
     * its own is not enough — draining exactly PS2_IRQ_DRAIN_MAX bytes and
     * then going empty is an ordinary burst (key repeat under load), and
     * reporting that as "controller may be wedged" would cry wolf on a
     * healthy keyboard.  The extra status read only happens on the rare
     * bound-exhausted path. */
    if (i == PS2_IRQ_DRAIN_MAX && (inb(PS2_STATUS_PORT) & PS2_STATUS_OBF))
        kbd_irq_overruns++;

    pic_send_EOI(1);
}

void irq1_handler(void) {
    ps2_irq1_handler();
}

/*
 * kbd_service — Consumer-side drain.
 *
 * Prints every queued event and reports overflow drops.  Runs in ordinary
 * kernel context where blocking on the serial port is harmless.
 */
void kbd_service(void) {
    kbd_event_t ev;

    while (kbd_dequeue(&ev)) {
        serial_print(ps2_key_name((ps2_key_t)ev.key));
        serial_print(ev.pressed ? " DOWN" : " UP");
        serial_print(" (shift=");
        serial_print((ev.modifiers & (MOD_LSHIFT | MOD_RSHIFT)) ? "1" : "0");
        serial_print(" ctrl=");
        serial_print((ev.modifiers & (MOD_LCTRL | MOD_RCTRL)) ? "1" : "0");
        serial_print(" alt=");
        serial_print((ev.modifiers & (MOD_LALT | MOD_RALT)) ? "1" : "0");
        serial_print(")\n");
    }

    uint32_t dropped = kbd_dropped_count();

    if (dropped != kbd_reported_drops) {
        serial_print("kbd: queue full, dropped ");
        serial_print_u32(dropped - kbd_reported_drops);
        serial_print(" event(s)\n");
        kbd_reported_drops = dropped;
    }

    uint32_t aux = kbd_aux_count();

    if (aux != kbd_reported_aux) {
        serial_print("kbd: discarded ");
        serial_print_u32(aux - kbd_reported_aux);
        serial_print(" byte(s) tagged AUX\n");
        kbd_reported_aux = aux;
    }

    uint32_t overruns = kbd_irq_overrun_count();

    if (overruns != kbd_reported_overruns) {
        serial_print("kbd: IRQ drain limit hit ");
        serial_print_u32(overruns - kbd_reported_overruns);
        serial_print(" time(s); controller may be wedged\n");
        kbd_reported_overruns = overruns;
    }
}

/* Derived from modifier_state rather than tracked separately: a per-key flag
 * assigned from the last event alone goes stale when both keys of a pair are
 * held — press LShift, tap and release RShift, and the flag reads false while
 * LShift is still down.  modifier_state keeps a bit per physical key, so it
 * does not have that failure. */
bool ps2_shift_active(void) {
    return (modifier_state & (MOD_LSHIFT | MOD_RSHIFT)) != 0;
}

bool ps2_ctrl_active(void) {
    return (modifier_state & (MOD_LCTRL | MOD_RCTRL)) != 0;
}

bool ps2_alt_active(void) {
    return (modifier_state & (MOD_LALT | MOD_RALT)) != 0;
}
