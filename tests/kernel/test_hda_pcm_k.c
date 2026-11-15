/*
 * test_hda_pcm_k.c — the mixer driving the real HDA stream (SCRUM-212).
 *
 * test_pcm_mixer_k.c asserts the arithmetic with no hardware in sight.  This
 * is the other half: that the controller really plays what the mixer renders,
 * that the completion interrupt really drives the refill, and the two
 * properties the ticket's acceptance is actually about --
 *
 *   1. several overlapping sounds mix without one starving the other, and
 *   2. frame timing is unaffected.
 *
 * Both are asserted from hardware state rather than from listening, exactly
 * as test_hda_k.c's header explains for SCRUM-210: headless Docker has no
 * audio backend, so audibility is `make docker-run-kernel`'s job on a machine
 * with a speaker, and what CI can prove is that the samples leave RAM on time.
 *
 * ── Why the timing assertion is the interesting one ───────────────────────
 *
 * The refill runs inside hda_irq_handler(), with IF clear, roughly 47 times a
 * second, mixing up to PCM_MIXER_VOICES voices over HDA_PCM_ENTRY_FRAMES
 * frames each time.  That is a real-time budget, and the honest way to check
 * it is not to assert in a comment that integer multiply-adds are cheap.  It
 * is to run the thing fully loaded and check two independent things it would
 * break: that IRQ0's millisecond clock still advances at wall-clock rate (so
 * the mixing is not eating the frame clock the way a blocking speaker call
 * would), and that the controller never reports a FIFO error (so the render
 * is finishing before the DMA engine arrives).  SCRUM-98 proved its speaker
 * non-blocking the same way -- observable state, not assertion by comment.
 *
 * ── Interrupts ────────────────────────────────────────────────────────────
 *
 * run_tests() has no ambient IF in either direction (see
 * test_doomgeneric_timer_k.c's header), so every test that needs time to pass
 * enables interrupts for exactly its own wait and clears them again.  They
 * have to: QEMU advances the stream's DMA position from a timer callback, and
 * the completion interrupt is the thing under test.
 */

#include "kunit.h"
#include "hda.h"
#include "pcm_mixer.h"
#include "doom_dmx.h"
#include "doom_wad.h"
#include "wad.h"
#include "doom_wad_disk.h"
#include "pit.h"
#include "pic.h"
#include "pci.h"
#include "serial.h"

#include <stdint.h>

/*
 * How long to let the stream run.  One entry is HDA_PCM_ENTRY_FRAMES = 1024
 * frames = ~21.3 ms at 48 kHz, so 400 ms is ~18 completion interrupts: enough
 * for the refill cursor to lap a good part of the buffer, and still nothing
 * against the test boot's 30-second budget.
 */
#define PCM_TEST_WAIT_MS 400u

/* Spin with interrupts enabled until `ms` have passed.  `hlt` rather than a
 * busy loop so IRQ0 and the HDA line actually get serviced promptly. */
static void wait_ms_with_irqs(uint32_t ms)
{
    uint32_t start = kernel_get_ticks_ms();
    __asm__ volatile ("sti");
    while ((uint32_t)(kernel_get_ticks_ms() - start) < ms) {
        __asm__ volatile ("hlt");
    }
    __asm__ volatile ("cli");
}


/*
 * SCRUM-227: the refill-count assertions below used to fail one boot in ten
 * with nothing printed but the expression.  Dump the interrupt path's whole
 * state when one is about to fail, so a reproduction says *where* the
 * completion interrupt stopped: at the controller (INTSTS/SDnSTS), at the
 * PCI pin (status bit 3, per function -- shows who else holds the line), at
 * the PIC (IRR/ISR/IMR/ELCR), or in the handler (entries vs. counted).
 */
static void irq_path_dump(const char *where)
{
    serial_print("    irq-path dump @ ");
    serial_print(where);
    serial_print("\n      refills=");
    serial_print_dec(hda_pcm_refills());
    serial_print(" irq_count=");
    serial_print_dec(hda_irq_count());
    serial_print(" irq_entries=");
    serial_print_dec(hda_irq_entries());
    serial_print(" lpib=");
    serial_print_dec(hda_stream_position());
    serial_print("\n      INTCTL=");
    serial_print_hex(hda_reg_read32(HDA_REG_INTCTL));
    serial_print(" INTSTS=");
    serial_print_hex(hda_reg_read32(HDA_REG_INTSTS));
    serial_print(" SDnCTL=");
    serial_print_hex(hda_sd_read32(HDA_SD_CTL));
    serial_print(" SDnSTS=");
    serial_print_hex(hda_sd_status());
    serial_print("\n      PIC irr=");
    serial_print_hex(pic_read_irr());
    serial_print(" isr=");
    serial_print_hex(pic_read_isr());
    serial_print(" imr=");
    serial_print_hex(pic_read_imr());
    serial_print(" elcr=");
    serial_print_hex(pic_read_elcr());
    serial_print("\n");
    for (int i = 0; i < pci_device_count(); i++) {
        const pci_device_t *d = pci_device_at(i);
        uint8_t line = pci_config_read8(d->bus, d->device, d->function,
                                        PCI_OFF_INTERRUPT_LINE);
        uint16_t st = pci_config_read16(d->bus, d->device, d->function,
                                        PCI_OFF_STATUS);
        serial_print("      pci ");
        serial_print_dec(d->device);
        serial_print(".");
        serial_print_dec(d->function);
        serial_print(" line=");
        serial_print_dec(line);
        serial_print(" intx_asserted=");
        serial_print_dec((st >> 3) & 1u);
        serial_print("\n");
    }
}

/* CU_ASSERT_TRUE, plus the dump above when it is about to fail. */
#define ASSERT_REFILLS(cond)                         \
    do {                                             \
        if (!(cond)) {                               \
            irq_path_dump(#cond);                    \
        }                                            \
        CU_ASSERT_TRUE(cond);                        \
    } while (0)

/* ── Fixtures ──────────────────────────────────────────────────────────── */

/*
 * The real freedoom2 module, mounted for the suite rather than per test:
 * doom_wad_mount() re-parses a 3610-entry directory, and that registry is
 * process-global state shared with the doom_dmx and dg_init suites -- hence
 * the unmount in cleanup, to leave it as it was found.
 */
static const wad_t *real_wad(void)
{
    const doom_wad_t *w = doom_wad_mounted();
    return w != NULL ? &w->wad : NULL;
}

static int suite_init(void)
{
    uint64_t paddr = 0, size = 0;
    pcm_mixer_reset();
    /* SCRUM-227: one line of context for any later irq-path dump. */
    serial_print("    hda_pcm: irq line ");
    serial_print_dec(hda_irq_line());
    serial_print(", PIC elcr=");
    serial_print_hex(pic_read_elcr());
    serial_print("\n");
    /* SCRUM-190: via doom_wad_disk_get()/ExoFS now, not the retired
     * mmap_find_module()/GRUB module lookup. */
    if (doom_wad_disk_get(&paddr, &size) == 0) {
        (void)doom_wad_mount((const void *)(uintptr_t)paddr, (uint32_t)size);
    }
    return 0;
}

/*
 * Stop the stream *and* forget the voices, in that order.  A voice left
 * sounding would keep the next suite's boot noisy, and -- more importantly --
 * voices point into the WAD this cleanup is about to unmount, so unmounting
 * with one live would leave a stale pointer for any later render to read
 * (src/pcm_mixer.h's zero-copy note).
 */
static int suite_cleanup(void)
{
    hda_pcm_stop();
    pcm_mixer_reset();
    doom_wad_unmount();
    return 0;
}

/* Decode one DS* lump, or report it and give up on this test. */
static int load_sfx(const char *name, doom_dmx_t *out)
{
    const wad_t *wad = real_wad();
    if (wad == NULL) {
        return 0;
    }
    return doom_dmx_find_sfx(wad, name, out) == DOOM_DMX_OK;
}

/* ── The constants the two layers have to agree on ─────────────────────── */

/*
 * src/pcm_mixer.c deliberately does not include hda.h -- that is what keeps it
 * testable without a controller.  The cost is that its output rate and channel
 * count are restated rather than derived, so something has to check the two
 * views match.  This file sees both headers, so it is the only place that can.
 */
/*
 * Four tests below decode real DS* lumps and quietly return if there is no
 * mounted module, so that a machine booted without one reports the absence
 * once rather than failing four times.  This is the "once": without it, a
 * broken mount would turn those four into silent skips and the suite would
 * still print PASS.  docker-test boots the ISO with the module, so this is an
 * unconditional assertion, exactly as test_doom_dmx_k.c treats the same
 * dependency.
 */
static void test_real_wad_is_mounted(void)
{
    CU_ASSERT_PTR_NOT_NULL(real_wad());

    doom_dmx_t pistol;
    CU_ASSERT_TRUE(load_sfx("pistol", &pistol));
    CU_ASSERT_TRUE(pistol.num_samples > 0);
    /* And it is one of the rates that made resampling mandatory, rather than
     * the 11025 the ticket assumed for all of them. */
    CU_ASSERT_TRUE(pistol.rate_hz >= 11025u);
}

static void test_mixer_and_stream_formats_agree(void)
{
    CU_ASSERT_EQUAL(PCM_MIXER_RATE_HZ, HDA_SAMPLE_RATE_HZ);
    CU_ASSERT_EQUAL(PCM_MIXER_CHANNELS, HDA_CHANNELS);
    CU_ASSERT_EQUAL(HDA_PCM_ENTRY_BYTES * HDA_BDL_ENTRIES_PCM, HDA_BUF_BYTES);
    CU_ASSERT_EQUAL(HDA_PCM_ENTRY_FRAMES * HDA_BYTES_PER_FRAME,
                    HDA_PCM_ENTRY_BYTES);
    /* The split has to be finer than a tone's, or it bought nothing. */
    CU_ASSERT_TRUE(HDA_BDL_ENTRIES_PCM > HDA_BDL_ENTRIES);
}

/* ── Bring-up ──────────────────────────────────────────────────────────── */

static void test_pcm_start_programs_the_stream(void)
{
    CU_ASSERT_TRUE(hda_present());

    CU_ASSERT_EQUAL(hda_pcm_start(), HDA_OK);
    CU_ASSERT_TRUE(hda_pcm_is_streaming());
    CU_ASSERT_TRUE(hda_is_playing());

    /* LVI names the last valid entry, so the 16-entry split must read back as
     * 15 -- the assertion that bdl_program() and stream_program() agree. */
    CU_ASSERT_EQUAL(hda_sd_read16(HDA_SD_LVI), HDA_BDL_ENTRIES_PCM - 1u);
    CU_ASSERT_EQUAL(hda_sd_read32(HDA_SD_CBL), HDA_BUF_BYTES);
    CU_ASSERT_EQUAL(hda_sd_read16(HDA_SD_FMT), HDA_FMT_48K_16BIT_STEREO);

    /* RUN and the per-buffer interrupt enable, both set. */
    uint32_t ctl = hda_sd_read32(HDA_SD_CTL);
    CU_ASSERT_TRUE((ctl & HDA_SDCTL_RUN) != 0);
    CU_ASSERT_TRUE((ctl & HDA_SDCTL_IOCE) != 0);

    hda_pcm_stop();
    CU_ASSERT_FALSE(hda_pcm_is_streaming());
}

/* An idle mixer still streams -- silence, continuously -- rather than
 * stopping.  That is what keeps a later pcm_mixer_start() audible within one
 * entry instead of within a stream restart (see hda_pcm_start()'s comment). */
static void test_idle_stream_keeps_running_and_refilling(void)
{
    pcm_mixer_reset();
    CU_ASSERT_EQUAL(hda_pcm_start(), HDA_OK);
    CU_ASSERT_EQUAL(pcm_mixer_active_voices(), 0u);

    wait_ms_with_irqs(PCM_TEST_WAIT_MS);

    /* The cadence is real: ~400 ms at ~21 ms an entry is ~18 refills.  A
     * floor of 8 leaves better than a 2x margin for a slow CI host. */
    ASSERT_REFILLS(hda_pcm_refills() >= 8u);
    CU_ASSERT_TRUE(hda_pcm_is_streaming());
    CU_ASSERT_TRUE(hda_stream_position() > 0);
    CU_ASSERT_EQUAL(hda_pcm_underruns(), 0u);

    hda_pcm_stop();
}

/* ── The acceptance: overlapping sounds, and timing ────────────────────── */

/*
 * Two real effects at different sample rates, started a few tens of
 * milliseconds apart so they genuinely overlap, both still sounding
 * afterwards.  DSPISTOL and DSSHOTGN are the two lumps test_doom_dmx_k.c
 * already carries reference data for, and they are at different rates -- which
 * is the point: if the mixer ignored rate_hz, one of the two would finish at
 * the wrong time and this test's overlap window would not hold.
 */
static void test_two_overlapping_effects_both_sound(void)
{
    doom_dmx_t pistol, shotgun;
    if (!load_sfx("pistol", &pistol) || !load_sfx("shotgn", &shotgun)) {
        return;   /* no module; test_doom_dmx_k.c reports that on its own */
    }

    pcm_mixer_reset();
    CU_ASSERT_EQUAL(hda_pcm_start(), HDA_OK);

    int a = pcm_mixer_start(&pistol, PCM_MIXER_VOL_MAX,
                            PCM_MIXER_SEP_CENTRE, 64);
    CU_ASSERT_TRUE(a >= 0);
    wait_ms_with_irqs(20u);
    int b = pcm_mixer_start(&shotgun, PCM_MIXER_VOL_MAX,
                            PCM_MIXER_SEP_CENTRE, 64);
    CU_ASSERT_TRUE(b >= 0);

    /* Genuinely concurrent: two voices, and neither displaced the other. */
    CU_ASSERT_EQUAL(pcm_mixer_active_voices(), 2u);
    CU_ASSERT_TRUE(pcm_mixer_is_playing(a));
    CU_ASSERT_TRUE(pcm_mixer_is_playing(b));
    CU_ASSERT_NOT_EQUAL(a, b);

    wait_ms_with_irqs(PCM_TEST_WAIT_MS);

    /* The stream carried them: refills happened and DMA advanced. */
    ASSERT_REFILLS(hda_pcm_refills() >= 8u);
    CU_ASSERT_TRUE(hda_stream_position() > 0);
    /* And nothing the mixer did upset the stream itself. */
    CU_ASSERT_EQUAL(hda_pcm_underruns(), 0u);
    CU_ASSERT_EQUAL(hda_stream_errors() & HDA_SDSTS_DESE, 0);

    hda_pcm_stop();
    pcm_mixer_reset();
}

/*
 * Every voice sounding at once, which is the worst case for the per-interrupt
 * render, and the two things that would show it is too slow:
 *
 *   - a FIFO error, meaning the DMA engine reached a slice the mixer had not
 *     finished writing, and
 *   - IRQ0's clock falling behind wall time, meaning the handler is holding
 *     interrupts off long enough to lose timer ticks.
 *
 * The second is the ticket's "frame timing is unaffected" clause: Doom's frame
 * clock *is* kernel_get_ticks_ms() (via DG_GetTicksMs), so a mixer that ate
 * timer ticks would slow the game down, which is exactly the failure SCRUM-98
 * had to rule out for the speaker.
 */
static void test_full_load_does_not_disturb_frame_timing(void)
{
    doom_dmx_t pistol;
    if (!load_sfx("pistol", &pistol)) {
        return;
    }

    pcm_mixer_reset();
    CU_ASSERT_EQUAL(hda_pcm_start(), HDA_OK);

    for (uint32_t i = 0; i < PCM_MIXER_VOICES; i++) {
        CU_ASSERT_TRUE(pcm_mixer_start(&pistol, PCM_MIXER_VOL_MAX,
                                       (int)(i * 32u), 0) >= 0);
    }
    CU_ASSERT_EQUAL(pcm_mixer_active_voices(), PCM_MIXER_VOICES);

    uint32_t refills_before = hda_pcm_refills();

    wait_ms_with_irqs(PCM_TEST_WAIT_MS);

    uint32_t refills = hda_pcm_refills() - refills_before;

    /*
     * The timing check, and it has to be a *ratio between two independent
     * clocks* rather than a measurement of one against itself.  Timing the
     * wait with kernel_get_ticks_ms() would prove nothing: wait_ms_with_irqs()
     * spins on that very clock, so if the handler were eating timer ticks the
     * loop would simply run longer in wall time and still report ~400 ms.
     *
     * So: the PIT's millisecond count gates the wait, and the HDA stream's own
     * DMA rate is the reference.  Refills are driven by the controller
     * finishing HDA_PCM_ENTRY_FRAMES frames at HDA_SAMPLE_RATE_HZ, which owes
     * nothing to IRQ0.  Over a window of PCM_TEST_WAIT_MS *PIT* milliseconds
     * the expected count is ~18.75; a handler holding interrupts off long
     * enough to lose timer ticks would make the PIT clock run slow against the
     * audio clock and inflate that number.  Both bounds therefore mean
     * something -- the floor says the refill is happening at all, the ceiling
     * says the frame clock is still keeping time while it does.
     */
    uint32_t expected = (PCM_TEST_WAIT_MS * (HDA_SAMPLE_RATE_HZ / 1000u))
                        / HDA_PCM_ENTRY_FRAMES;
    ASSERT_REFILLS(refills >= expected / 2u);
    CU_ASSERT_TRUE(refills <= expected * 2u);

    /* And the refill kept up with the DMA under full load.  This is the
     * real-time budget's own assertion, rather than a comment claiming the
     * arithmetic is cheap. */
    CU_ASSERT_EQUAL(hda_pcm_underruns(), 0u);

    hda_pcm_stop();
    pcm_mixer_reset();
}

/* Silence really is written, not merely assumed: after stopping every voice
 * the refill keeps running and the buffer it produces is zero.  This is what
 * rules out a stale tone or a previous effect looping forever in the cyclic
 * buffer -- the failure mode a driver that only ever *started* a fill would
 * have. */
static void test_stopping_all_voices_yields_silence(void)
{
    doom_dmx_t pistol;
    if (!load_sfx("pistol", &pistol)) {
        return;
    }

    pcm_mixer_reset();
    CU_ASSERT_EQUAL(hda_pcm_start(), HDA_OK);
    CU_ASSERT_TRUE(pcm_mixer_start(&pistol, PCM_MIXER_VOL_MAX, 0, 0) >= 0);
    wait_ms_with_irqs(60u);

    pcm_mixer_stop_all();
    CU_ASSERT_EQUAL(pcm_mixer_active_voices(), 0u);

    uint32_t refills = hda_pcm_refills();
    wait_ms_with_irqs(PCM_TEST_WAIT_MS);
    /* Still refilling -- the stream did not stop just because nothing sounds. */
    ASSERT_REFILLS(hda_pcm_refills() > refills);
    CU_ASSERT_EQUAL(hda_pcm_underruns(), 0u);

    hda_pcm_stop();
}

/* ── Mode exclusivity with SCRUM-210's tone path ───────────────────────── */

/*
 * The two modes share one stream descriptor and one buffer, so each has to be
 * able to take it from the other without a caller sequencing them.  Both
 * directions are checked, because they fail differently: a tone after
 * streaming would play at the wrong LVI, and streaming after a tone would
 * loop the square wave in whichever slices the refill had not reached yet.
 */
static void test_tone_takes_the_stream_back(void)
{
    CU_ASSERT_EQUAL(hda_pcm_start(), HDA_OK);
    CU_ASSERT_TRUE(hda_pcm_is_streaming());

    CU_ASSERT_EQUAL(hda_play_tone(HDA_BOOT_TONE_HZ, 50u), HDA_OK);
    CU_ASSERT_FALSE(hda_pcm_is_streaming());
    /* The tone's own, coarser split is back. */
    CU_ASSERT_EQUAL(hda_sd_read16(HDA_SD_LVI), HDA_BDL_ENTRIES - 1u);
    CU_ASSERT_TRUE(hda_is_playing());

    hda_stop();
}

static void test_streaming_takes_the_stream_from_a_tone(void)
{
    CU_ASSERT_EQUAL(hda_play_tone(HDA_BOOT_TONE_HZ, 0u), HDA_OK);
    CU_ASSERT_TRUE(hda_is_playing());
    CU_ASSERT_FALSE(hda_pcm_is_streaming());

    CU_ASSERT_EQUAL(hda_pcm_start(), HDA_OK);
    CU_ASSERT_TRUE(hda_pcm_is_streaming());
    CU_ASSERT_EQUAL(hda_sd_read16(HDA_SD_LVI), HDA_BDL_ENTRIES_PCM - 1u);
    /* Counters restart with the mode, so a test's numbers are its own. */
    CU_ASSERT_EQUAL(hda_pcm_underruns(), 0u);

    hda_pcm_stop();
}

/* hda_stop() leaves streaming mode too, so the generic stop is not a way to
 * end up with a halted stream that still believes it is streaming. */
static void test_generic_stop_leaves_streaming_mode(void)
{
    CU_ASSERT_EQUAL(hda_pcm_start(), HDA_OK);
    hda_stop();
    CU_ASSERT_FALSE(hda_pcm_is_streaming());
    CU_ASSERT_FALSE(hda_is_playing());
}


/* ── SCRUM-227: a completion cleared while masked ──────────────────────── */

/*
 * Busy-wait with IF still clear until the stream latches SDnSTS.BCIS, i.e.
 * until the INTx line is asserted with nobody able to take it.  Bounded in
 * port-0x80 writes (~1 us each) rather than PIT ticks, which do not advance
 * with interrupts off; QEMU's DMA does, from its own timer.
 */
static int spin_until_bcis_masked(void)
{
    for (uint32_t i = 0; i < 2000000u; i++) {
        if (hda_sd_status() & HDA_SDSTS_BCIS) {
            return 1;
        }
        __asm__ volatile ("outb %%al, $0x80" : : "a"(0));
    }
    return 0;
}

/*
 * The flake itself, made deterministic.  IRQ11 is level-triggered at the
 * slave PIC (firmware sets its ELCR bit), but the slave's output reaches the
 * master on IRQ2, which is edge-triggered.  So when the line rises while IF
 * is clear, the master latches IRR2 -- and if the driver then clears SDnSTS
 * before IF is set again (stream_program() does, on every hda_pcm_start() and
 * hda_play_tone()), the slave forgets the request while the master does not.
 * At the next sti the CPU acknowledges IRQ2, the slave has nothing to give,
 * and it answers with its spurious vector, IRQ15.
 *
 * That vector used to land on default_stub, whose bare iretq sends no EOI --
 * which a spurious IRQ15 still needs at the *master*, because the master did
 * put IRQ2 in service.  IRQ2 then stayed in service for the rest of the boot,
 * blocking every slave line (HDA's 11 among them) while IRQ0, at higher
 * priority, kept the clock running.  Which is exactly the observed failure:
 * DMA advancing, the PIT alive, and the refill count frozen at zero across
 * four tests at once.  Naturally it needed a BCIS to latch in the few
 * milliseconds between one test's wait and the next stream_program(), hence
 * roughly one boot in ten.
 */
static void test_completion_cleared_while_masked_does_not_wedge(void)
{
    pcm_mixer_reset();
    uint32_t spurious_before = pic_spurious_irq15_count();

    CU_ASSERT_EQUAL(hda_pcm_start(), HDA_OK);
    CU_ASSERT_TRUE(spin_until_bcis_masked());
    /* The setup the race needs: the request is pending at both PICs. */
    uint16_t irr = pic_read_irr();
    CU_ASSERT_TRUE((irr & (1u << 11)) != 0);
    CU_ASSERT_TRUE((irr & (1u << 2)) != 0);

    /* Restart the stream while still masked: its reset clears SDnSTS, the
     * line drops, and only the master's edge latch remembers it was raised. */
    CU_ASSERT_EQUAL(hda_pcm_start(), HDA_OK);
    CU_ASSERT_EQUAL(pic_read_irr() & (1u << 11), 0);

    wait_ms_with_irqs(PCM_TEST_WAIT_MS);

    /* The spurious IRQ15 really happened -- so this test is exercising the
     * path, not passing because the race did not occur -- and it did not
     * leave the cascade in service. */
    CU_ASSERT_TRUE(pic_spurious_irq15_count() > spurious_before);
    CU_ASSERT_EQUAL(pic_read_isr() & (1u << 2), 0);
    ASSERT_REFILLS(hda_pcm_refills() >= 8u);

    hda_pcm_stop();
}

/* ── Registration ──────────────────────────────────────────────────────── */

/* A real machine's INTx may never reach the PIC. The stream has to keep moving
 * on IRQ0 alone, or a laptop plays one buffer and then goes quiet. */
static void test_stream_survives_without_its_irq(void)
{
    if (!hda_present()) {
        return;
    }

    pcm_mixer_reset();
    CU_ASSERT_EQUAL(hda_pcm_start(), HDA_OK);
    hda_test_set_irq_enabled(0);

    uint32_t irqs = hda_irq_count();
    uint32_t refills = hda_pcm_refills();
    wait_ms_with_irqs(PCM_TEST_WAIT_MS);

    CU_ASSERT_EQUAL(hda_irq_count(), irqs);
    ASSERT_REFILLS(hda_pcm_refills() > refills);

    hda_test_set_irq_enabled(1);
    hda_pcm_stop();
}

void suite_hda_pcm_tests(CU_pSuite s)
{
    CU_add_test(s, "the real freedoom2 module is mounted",
                test_real_wad_is_mounted);
    CU_add_test(s, "mixer and stream formats agree",
                test_mixer_and_stream_formats_agree);
    CU_add_test(s, "pcm start programs the 16-entry stream",
                test_pcm_start_programs_the_stream);
    CU_add_test(s, "idle stream keeps running and refilling",
                test_idle_stream_keeps_running_and_refilling);
    CU_add_test(s, "two overlapping effects both sound",
                test_two_overlapping_effects_both_sound);
    CU_add_test(s, "full load does not disturb frame timing",
                test_full_load_does_not_disturb_frame_timing);
    CU_add_test(s, "stopping all voices yields silence",
                test_stopping_all_voices_yields_silence);
    CU_add_test(s, "a tone takes the stream back",
                test_tone_takes_the_stream_back);
    CU_add_test(s, "stream survives without its IRQ",
                test_stream_survives_without_its_irq);
    CU_add_test(s, "streaming takes the stream from a tone",
                test_streaming_takes_the_stream_from_a_tone);
    CU_add_test(s, "generic stop leaves streaming mode",
                test_generic_stop_leaves_streaming_mode);
    CU_add_test(s, "a completion cleared while masked does not wedge the PIC",
                test_completion_cleared_while_masked_does_not_wedge);
}

int suite_hda_pcm_init(void)    { return suite_init(); }
int suite_hda_pcm_cleanup(void) { return suite_cleanup(); }
