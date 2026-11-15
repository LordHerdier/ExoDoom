#include "hda.h"
#include "pci.h"
#include "idt.h"
#include "pic.h"
#include "pit.h"
#include "io.h"
#include "serial.h"
#ifdef AUDIO_PROFILE
#include "rtc.h"
#endif
#include "page_alloc.h"
#include "vmm.h"
#include "pcm_mixer.h"

#include <stddef.h>

/* src/isr.s — the vector wrapper that calls hda_irq_handler(). */
extern void irq_hda_stub(void);

/*
 * One BDL entry (HDA 1.0a §3.6.2): a physical address, a byte count, and a
 * flags word whose bit 0 asks for an interrupt when the controller finishes
 * that entry. Packed and 16 bytes by definition of the hardware layout, not
 * by preference -- the controller reads this array directly.
 */
typedef struct {
    uint64_t addr;
    uint32_t len;
    uint32_t flags;
} __attribute__((packed)) hda_bdl_entry_t;

#define HDA_BDL_IOC (1u << 0)

/*
 * Upper bound on every register poll in this file. An io_wait() is a write
 * to port 0x80, nominally ~1 us, so this is on the order of a tenth of a
 * second -- far longer than any of these handshakes legitimately takes, and
 * still bounded. hda_init() runs on the boot path: a controller that never
 * answers must cost a diagnostic line, not a hung CI boot.
 */
#define HDA_POLL_TRIES 100000u

static volatile uint8_t  *g_bar;         /* BAR 0, identity-mapped, PCD     */
static uint64_t           g_bar_base;
static const pci_device_t *g_dev;

static int      g_present;
static uint8_t  g_codec = 0xFF;          /* 0xFF = none found               */
static uint8_t  g_afg;                   /* audio function group node       */
static uint8_t  g_dac;                   /* output converter widget         */
static uint8_t  g_pin;                   /* output pin complex widget       */
static uint8_t  g_stream;                /* output stream descriptor index  */
static uint8_t  g_irq_line = 0xFF;

static uint32_t *g_corb;                 /* HDA_RING_ENTRIES dwords         */
static uint32_t *g_rirb;                 /* HDA_RING_ENTRIES x 2 dwords     */
static hda_bdl_entry_t *g_bdl;
static int16_t  *g_buf;

static uint16_t  g_corb_wp;
static uint16_t  g_rirb_rp;

static volatile uint32_t g_irq_count;
static volatile uint32_t g_irq_entries;   /* every handler entry, ours or not */
static volatile uint8_t  g_stream_err;

static volatile uint8_t  g_playing;
static volatile uint8_t  g_timed;
static volatile uint32_t g_deadline_ms;
static uint32_t          g_tone_hz;

/*
 * Streaming (PCM) mode, SCRUM-212. g_bdl_entries is how finely the buffer is
 * currently diced -- HDA_BDL_ENTRIES for a tone, HDA_BDL_ENTRIES_PCM for a
 * mixed stream -- and is what stream_program() programs LVI from, so each
 * mode's own start path sets it and neither has to undo the other's.
 *
 * g_pcm_write is the refill cursor: the next entry hda_irq_handler() will
 * render into. It trails the DMA engine's position and catches up rather than
 * assuming one interrupt per entry, so a coalesced or missed completion
 * costs a longer render on the next one instead of a permanent gap.
 */
static uint32_t          g_bdl_entries = HDA_BDL_ENTRIES;
static volatile uint8_t  g_streaming;
static volatile uint32_t g_pcm_write;
static volatile uint32_t g_pcm_refills;
static volatile uint32_t g_tick_ms;
static volatile uint32_t g_pcm_last_refill_ms;
static uint32_t g_pin_cfg;
static uint32_t g_codec_id;               /* vendor << 16 | device           */
static uint32_t g_ssid;                   /* the board's, see codec_setup()  */
static uint8_t  g_pin2;                   /* a second speaker pin, 0 = none  */
static int      g_quirk = -1;             /* index into g_quirks, -1 = none  */

/* The one amp on each output path that carries the cut, so the volume keys can
 * move it later. Two speaker pins sharing a DAC share its amp: one entry. */
#define HDA_MAX_VOL_AMPS 4
static uint8_t           g_vol_node[HDA_MAX_VOL_AMPS];
static uint32_t          g_vol_cap[HDA_MAX_VOL_AMPS];
static int               g_vol_n;
static volatile uint32_t g_atten_db = HDA_OUTPUT_ATTEN_DB;
static volatile int      g_muted;
static volatile uint32_t g_pcm_underruns;

/* ── MMIO access ───────────────────────────────────────────────────────── */

static inline uint8_t  mmio_r8 (uint32_t o) { return *(volatile uint8_t  *)(g_bar + o); }
static inline uint16_t mmio_r16(uint32_t o) { return *(volatile uint16_t *)(g_bar + o); }
static inline uint32_t mmio_r32(uint32_t o) { return *(volatile uint32_t *)(g_bar + o); }
static inline void mmio_w8 (uint32_t o, uint8_t  v) { *(volatile uint8_t  *)(g_bar + o) = v; }
static inline void mmio_w16(uint32_t o, uint16_t v) { *(volatile uint16_t *)(g_bar + o) = v; }
static inline void mmio_w32(uint32_t o, uint32_t v) { *(volatile uint32_t *)(g_bar + o) = v; }

/* Offset of `off` within this driver's output stream descriptor. */
static inline uint32_t sd(uint32_t off) { return HDA_SD_BASE(g_stream) + off; }

/*
 * Approximate microsecond delay. There is no calibrated microsecond clock in
 * this kernel -- the PIT runs at 1 kHz and kernel_get_ticks_ms() is too
 * coarse for the sub-millisecond waits HDA's reset sequence specifies -- so
 * this counts port-0x80 writes, the same ~1 us primitive src/pic.c already
 * relies on. It always waits *at least* the requested time on QEMU, which is
 * the direction that matters for a reset handshake.
 */
static void delay_us(uint32_t us)
{
    while (us--) {
        io_wait();
    }
}

static uint32_t reg_read_w(int width, uint32_t off)
{
    switch (width) {
    case 1:  return mmio_r8(off);
    case 2:  return mmio_r16(off);
    default: return mmio_r32(off);
    }
}

static int poll_reg(int width, uint32_t off, uint32_t mask, uint32_t want)
{
    for (uint32_t i = 0; i < HDA_POLL_TRIES; i++) {
        if ((reg_read_w(width, off) & mask) == want) {
            return HDA_OK;
        }
        io_wait();
    }
    return HDA_ETIMEDOUT;
}

/* speaker.c's idiom: save/restore rather than sti, so a caller that had IF
 * clear (a syscall, an ISR) keeps it that way. */
static inline uint64_t irq_save(void)
{
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    return flags;
}

static inline void irq_restore(uint64_t flags)
{
    __asm__ volatile ("pushq %0; popfq" : : "r"(flags) : "memory", "cc");
}

/* ── Controller discovery and reset ────────────────────────────────────── */

int hda_is_controller(uint16_t vendor_id, uint8_t class_code, uint8_t subclass)
{
    if (class_code != PCI_CLASS_MULTIMEDIA) {
        return 0;
    }
    return subclass == PCI_SUBCLASS_AUDIO_DEV ||
           (subclass == PCI_SUBCLASS_AUDIO && vendor_id == PCI_VENDOR_INTEL);
}

static int controller_find(void)
{
    g_dev = NULL;
    for (int i = 0; i < pci_device_count(); i++) {
        const pci_device_t *d = pci_device_at(i);
        if (d != NULL && hda_is_controller(d->vendor_id, d->class_code, d->subclass)) {
            g_dev = d;
            break;
        }
    }
    if (g_dev == NULL) {
        return HDA_ENODEV;
    }

    pci_bar_t bar;
    if (pci_bar_read(g_dev, 0, &bar) != PCI_OK || bar.is_io || bar.size == 0) {
        return HDA_ENODEV;
    }

    /* Firmware normally programs the BAR before GRUB runs; assign one only
     * if it did not. pci_bar_assign() updates *bar on success. */
    if (bar.base == 0 && pci_bar_assign(g_dev, 0, &bar) != PCI_OK) {
        return HDA_EMAP;
    }

    /* Bus mastering first: HDA drives its own DMA off the BDL, so without
     * it the stream descriptor runs and reads nothing. pci_enable_device()
     * sets it along with the memory decoder. */
    pci_enable_device(g_dev);

    if (pci_bar_map(&bar) != PCI_OK) {
        return HDA_EMAP;
    }

    g_bar_base = bar.base;
    g_bar = (volatile uint8_t *)(uintptr_t)bar.base;
    return HDA_OK;
}

static int controller_reset(void)
{
    /* Quiesce anything a previous hda_init() (or firmware) left running
     * before yanking CRST, so no DMA engine is mid-transfer across it. */
    mmio_w32(HDA_REG_INTCTL, 0);
    mmio_w8(HDA_REG_CORBCTL, 0);
    mmio_w8(HDA_REG_RIRBCTL, 0);

    mmio_w32(HDA_REG_GCTL, mmio_r32(HDA_REG_GCTL) & ~HDA_GCTL_CRST);
    if (poll_reg(4, HDA_REG_GCTL, HDA_GCTL_CRST, 0) != HDA_OK) {
        return HDA_ETIMEDOUT;
    }
    delay_us(100);

    mmio_w32(HDA_REG_GCTL, HDA_GCTL_CRST);
    if (poll_reg(4, HDA_REG_GCTL, HDA_GCTL_CRST, HDA_GCTL_CRST) != HDA_OK) {
        return HDA_ETIMEDOUT;
    }

    /* The spec gives codecs 25 frames (521 us) to report themselves in
     * STATESTS after CRST rises. Reading it earlier finds an empty link on
     * hardware that is merely slow, which is indistinguishable from having
     * no codec at all -- so this wait is correctness, not politeness. */
    delay_us(1000);
    return HDA_OK;
}

static int codec_detect(void)
{
    /* STATESTS is a bitmap of codec addresses that answered. It is
     * write-1-to-clear and deliberately left uncleared here: nothing in this
     * driver uses unsolicited responses or WAKEEN, and leaving it set makes
     * "a codec answered" observable to hda_dump() and to the KUnit suite
     * long after init. */
    uint16_t sts = mmio_r16(HDA_REG_STATESTS);
    for (uint8_t i = 0; i < 15; i++) {
        if (sts & (1u << i)) {
            g_codec = i;
            return HDA_OK;
        }
    }
    g_codec = 0xFF;
    return HDA_ENOCODEC;
}

/* ── CORB / RIRB ───────────────────────────────────────────────────────── */

static int rings_init(void)
{
    if (g_corb == NULL) {
        /* Two contiguous pages: CORB (256 x 4 B) in the first, RIRB
         * (256 x 8 B) in the second. Both bases must be 128-byte aligned;
         * page alignment is stricter than that, so it comes for free. */
        void *pages = alloc_pages_contig_owned(PAGE_OWNER_KERNEL, 2);
        if (pages == NULL) {
            return HDA_ENOMEM;
        }
        g_corb = (uint32_t *)pages;
        g_rirb = (uint32_t *)((uint8_t *)pages + 4096);
    }

    for (uint32_t i = 0; i < HDA_RING_ENTRIES; i++) {
        g_corb[i] = 0;
        g_rirb[i * 2] = 0;
        g_rirb[i * 2 + 1] = 0;
    }

    uint64_t corb_phys = (uint64_t)(uintptr_t)g_corb;
    uint64_t rirb_phys = (uint64_t)(uintptr_t)g_rirb;

    /* CORB. Stop the engine before repointing it; the size register is
     * read-only while it runs. */
    mmio_w8(HDA_REG_CORBCTL, 0);
    (void)poll_reg(1, HDA_REG_CORBCTL, HDA_CORBCTL_RUN, 0);
    mmio_w8(HDA_REG_CORBSIZE, HDA_RINGSIZE_256);
    mmio_w32(HDA_REG_CORBLBASE, (uint32_t)corb_phys);
    mmio_w32(HDA_REG_CORBUBASE, (uint32_t)(corb_phys >> 32));

    /* The read-pointer reset is a two-step handshake: set bit 15, wait for
     * the controller to acknowledge by reading it back set, then clear it
     * and wait for that. Neither wait is fatal -- Linux's azx_reset_corb_rp()
     * warns and continues too, because some controllers (QEMU's included)
     * complete the reset synchronously and never present the intermediate
     * state to be observed. What matters is the final value, asserted below. */
    mmio_w16(HDA_REG_CORBRP, HDA_CORBRP_RST);
    (void)poll_reg(2, HDA_REG_CORBRP, HDA_CORBRP_RST, HDA_CORBRP_RST);
    mmio_w16(HDA_REG_CORBRP, 0);
    (void)poll_reg(2, HDA_REG_CORBRP, HDA_CORBRP_RST, 0);

    mmio_w16(HDA_REG_CORBWP, 0);
    g_corb_wp = 0;
    mmio_w8(HDA_REG_CORBCTL, HDA_CORBCTL_RUN);

    /* RIRB. RINTCNT = 1 means "count every response"; the response
     * interrupt itself stays disabled (RIRBCTL bit 0 clear) because
     * hda_codec_verb() polls -- see its comment. */
    mmio_w8(HDA_REG_RIRBCTL, 0);
    mmio_w8(HDA_REG_RIRBSIZE, HDA_RINGSIZE_256);
    mmio_w32(HDA_REG_RIRBLBASE, (uint32_t)rirb_phys);
    mmio_w32(HDA_REG_RIRBUBASE, (uint32_t)(rirb_phys >> 32));
    mmio_w16(HDA_REG_RIRBWP, HDA_RIRBWP_RST);
    /*
     * RINTCNT is "raise the response interrupt every N responses", but it is
     * also a *flow-control* limit on the command engine: a controller stops
     * fetching from the CORB once N unread responses have accumulated and
     * only resumes when software clears RIRBSTS.RINTFL. QEMU implements
     * exactly that (hw/audio/intel-hda.c's intel_hda_corb_run() bails out on
     * `rirb_count == rirb_cnt`), so the obvious RINTCNT = 1 stalls the ring
     * after a single verb unless every caller clears RIRBSTS first --
     * which is why hda_codec_verb() clears it on both sides of a command.
     * 0xFF keeps the throttle far away from a driver that sends verbs one at
     * a time; the interrupt it counts toward is disabled anyway (RINTCTL
     * stays clear, see below).
     */
    mmio_w16(HDA_REG_RINTCNT, 0xFF);
    g_rirb_rp = 0;
    mmio_w8(HDA_REG_RIRBSTS, 0x05);      /* clear RINTFL | RIRBOIS          */
    mmio_w8(HDA_REG_RIRBCTL, HDA_RIRBCTL_DMAEN);

    if ((mmio_r8(HDA_REG_CORBCTL) & HDA_CORBCTL_RUN) == 0 ||
        (mmio_r8(HDA_REG_RIRBCTL) & HDA_RIRBCTL_DMAEN) == 0) {
        return HDA_ETIMEDOUT;
    }
    return HDA_OK;
}

int hda_codec_verb(uint8_t codec, uint8_t node, uint32_t verb, uint32_t *resp)
{
    if (!g_present || g_corb == NULL) {
        return HDA_ENODEV;
    }

    uint32_t cmd = ((uint32_t)(codec & 0xF) << 28)
                 | ((uint32_t)node << 20)
                 | (verb & 0xFFFFF);

    uint64_t flags = irq_save();

    /* Clear any latched response-interrupt flag before sending: it is what
     * releases the controller's CORB fetch throttle (see RINTCNT in
     * rings_init()). Safe unconditionally -- the previous response has
     * already been consumed by the time another verb is sent. */
    mmio_w8(HDA_REG_RIRBSTS, 0x05);

    uint16_t wp = (uint16_t)((g_corb_wp + 1) % HDA_RING_ENTRIES);
    g_corb[wp] = cmd;
    /* The controller reads the ring by DMA, so the entry has to be in
     * memory before the write pointer that publishes it. There is no cache
     * flush to do on x86 (DMA snoops), but the compiler must not reorder. */
    __asm__ volatile ("" ::: "memory");
    mmio_w16(HDA_REG_CORBWP, wp);
    g_corb_wp = wp;

    uint32_t i;
    for (i = 0; i < HDA_POLL_TRIES; i++) {
        if ((mmio_r16(HDA_REG_RIRBWP) & 0xFF) != g_rirb_rp) {
            break;
        }
        io_wait();
    }
    if (i == HDA_POLL_TRIES) {
        irq_restore(flags);
        return HDA_ETIMEDOUT;
    }

    g_rirb_rp = (uint16_t)((g_rirb_rp + 1) % HDA_RING_ENTRIES);
    if (resp != NULL) {
        *resp = g_rirb[g_rirb_rp * 2];
    }
    mmio_w8(HDA_REG_RIRBSTS, 0x05);

    irq_restore(flags);
    return HDA_OK;
}

/* ── Codec widget walk ─────────────────────────────────────────────────── */

static int verb_get(uint8_t node, uint32_t param, uint32_t *out)
{
    return hda_codec_verb(g_codec, node,
                          HDA_VERB_GET_PARAMETER | (param & 0xFF), out);
}

/* ── Output routing ────────────────────────────────────────────────────── */

uint32_t hda_output_gain_at(uint32_t amp_cap, uint32_t atten_db)
{
    uint32_t cut = (atten_db * 4u + HDA_AMPCAP_STEP_QDB(amp_cap) / 2u)
                   / HDA_AMPCAP_STEP_QDB(amp_cap);
    uint32_t zero_db = HDA_AMPCAP_OFFSET(amp_cap);
    return cut >= zero_db ? 0 : zero_db - cut;
}

uint32_t hda_output_gain(uint32_t amp_cap)
{
    return hda_output_gain_at(amp_cap, HDA_OUTPUT_ATTEN_DB);
}

/* ── Board fixes ───────────────────────────────────────────────────────── */

/*
 * The bass speaker amps on these Yogas sit behind Realtek's vendor
 * coefficients on node 0x20: pick an amp at index 0x24 (0x41 left, 0x46
 * right), then four register writes through index 0x26, each a register,
 * a zero, a value and 0xB020. The values are Linux's
 * (ALC287_FIXUP_YOGA9_14IAP7_BASS_SPK); what each register means is not
 * public. Without them the pin plays into amps that are switched off.
 */
#define CI(x) (HDA_VERB_SET_COEF_INDEX | (x))
#define PC(x) (HDA_VERB_SET_PROC_COEF | (x))
static const uint32_t g_yoga_bass_amp_verbs[] = {
    CI(0x24), PC(0x41),
    CI(0x26), PC(0x0c), PC(0x00), PC(0x1a), PC(0xb020),
    CI(0x26), PC(0x0f), PC(0x00), PC(0x42), PC(0xb020),
    CI(0x26), PC(0x10), PC(0x00), PC(0x40), PC(0xb020),
    CI(0x26), PC(0x02), PC(0x00), PC(0x00), PC(0xb020),

    CI(0x24), PC(0x46),
    CI(0x26), PC(0x0c), PC(0x00), PC(0x2a), PC(0xb020),
    CI(0x26), PC(0x0f), PC(0x00), PC(0x46), PC(0xb020),
    CI(0x26), PC(0x10), PC(0x00), PC(0x44), PC(0xb020),
    CI(0x26), PC(0x02), PC(0x00), PC(0x00), PC(0xb020),
};
#undef CI
#undef PC

typedef struct {
    uint32_t        codec_id;
    uint32_t        ssid;
    uint8_t         pin;        /* the pin whose Configuration Default lies */
    uint32_t        pin_cfg;    /* what it is really wired to               */
    uint8_t         dac;        /* the DAC its speakers should share        */
    uint8_t         coef_node;  /* where coef_verbs go                      */
    const uint32_t *coef_verbs;
    uint32_t        coef_count;
} hda_quirk_t;

/*
 * 0x90170121 is "fixed function, internal, speaker". DAC 0x02 is the one the
 * upper speakers use and the one with a volume amp; left to itself a driver
 * hands the bass pin a spare DAC (0x06) that has none, which is a bass that
 * the volume cannot reach.
 */
static const hda_quirk_t g_quirks[] = {
    { 0x10EC0287, 0x17AA3869, 0x17, 0x90170121, 0x02, 0x20,   /* Yoga 7 14IAL7 */
      g_yoga_bass_amp_verbs,
      sizeof(g_yoga_bass_amp_verbs) / sizeof(g_yoga_bass_amp_verbs[0]) },
    { 0x10EC0287, 0x17AA3801, 0x17, 0x90170121, 0x02, 0x20,   /* Yoga 9 14IAP7 */
      g_yoga_bass_amp_verbs,
      sizeof(g_yoga_bass_amp_verbs) / sizeof(g_yoga_bass_amp_verbs[0]) },
};
#define HDA_NUM_QUIRKS ((int)(sizeof(g_quirks) / sizeof(g_quirks[0])))

static int quirk_find(uint32_t codec_id, uint32_t ssid)
{
    for (int i = 0; i < HDA_NUM_QUIRKS; i++) {
        if (g_quirks[i].codec_id == codec_id && g_quirks[i].ssid == ssid) {
            return i;
        }
    }
    return -1;
}

int hda_quirk_known(uint32_t codec_id, uint32_t ssid)
{
    return quirk_find(codec_id, ssid) >= 0;
}

uint32_t hda_quirk_pin_config(uint32_t codec_id, uint32_t ssid,
                              uint8_t pin, uint32_t reported)
{
    int q = quirk_find(codec_id, ssid);
    if (q >= 0 && g_quirks[q].pin == pin) {
        return g_quirks[q].pin_cfg;
    }
    return reported;
}

/* Longest pin-to-DAC walk: pin, mixer, selector, DAC is the usual worst case,
 * and the bound is also what stops a loop in a connection graph. */
#define HDA_MAX_PATH 6
#define HDA_MAX_CONN 16

static uint8_t g_path[HDA_MAX_PATH];
static uint8_t g_path_sel[HDA_MAX_PATH];   /* index of the next node in this one's list */
static uint8_t g_path_conns[HDA_MAX_PATH]; /* how many connections this one has */

/* Read a widget's connection list. Entries with the top bit set mean "every
 * node from the previous entry up to this one". Returns how many were stored. */
static int conn_list(uint8_t node, uint8_t *out)
{
    uint32_t r;
    if (verb_get(node, HDA_PARAM_CONN_LIST_LEN, &r) != HDA_OK) {
        return 0;
    }
    uint32_t len = r & 0x7F;
    uint32_t per = (r & 0x80) ? 2u : 4u;
    uint32_t bits = 32u / per;
    uint32_t range_bit = 1u << (bits - 1u);
    uint32_t id_mask = range_bit - 1u;

    int n = 0;
    uint32_t prev = 0;
    for (uint32_t i = 0; i < len; i += per) {
        if (hda_codec_verb(g_codec, node, HDA_VERB_GET_CONN_LIST | i, &r) != HDA_OK) {
            return n;
        }
        for (uint32_t j = 0; j < per && i + j < len; j++) {
            uint32_t e = (r >> (j * bits)) & ((1u << (bits - 1u)) | id_mask);
            uint32_t id = e & id_mask;
            uint32_t from = (e & range_bit) ? prev + 1u : id;
            for (uint32_t v = from; v <= id && n < HDA_MAX_CONN; v++) {
                out[n++] = (uint8_t)v;
            }
            prev = id;
        }
    }
    return n;
}

/* Depth-first from a pin back to a DAC, filling g_path. `want` names the one
 * DAC to accept, 0 for any. Returns the path's length, or 0 if this node leads
 * to none. */
static int path_to_dac(uint8_t node, int depth, uint8_t want)
{
    uint32_t caps;
    if (depth >= HDA_MAX_PATH ||
        verb_get(node, HDA_PARAM_AUDIO_WIDGET_CAP, &caps) != HDA_OK) {
        return 0;
    }

    uint32_t type = HDA_WIDGET_TYPE(caps);
    if (type == HDA_WIDGET_AUDIO_OUT) {
        if (want != 0 && node != want) {
            return 0;
        }
        g_path[depth] = node;
        g_path_sel[depth] = 0;
        g_path_conns[depth] = 0;
        return depth + 1;
    }
    if (type != HDA_WIDGET_PIN_COMPLEX && type != HDA_WIDGET_MIXER &&
        type != HDA_WIDGET_SELECTOR) {
        return 0;
    }

    uint8_t conns[HDA_MAX_CONN];
    int n = conn_list(node, conns);
    for (int i = 0; i < n; i++) {
        int len = path_to_dac(conns[i], depth + 1, want);
        if (len != 0) {
            g_path[depth] = node;
            g_path_sel[depth] = (uint8_t)i;
            g_path_conns[depth] = (uint8_t)n;
            return len;
        }
    }
    return 0;
}

/* Which output pin to prefer. A laptop has several, and the first is not
 * necessarily the speaker: an unconnected one is wired to nothing at all. */
static int pin_rank(uint32_t cfg)
{
    if (HDA_PINCFG_CONN(cfg) == HDA_PINCFG_CONN_NONE) {
        return 0;
    }
    switch (HDA_PINCFG_DEVICE(cfg)) {
    case HDA_PINCFG_DEV_SPEAKER:  return 4;
    case HDA_PINCFG_DEV_LINE_OUT: return 3;
    case HDA_PINCFG_DEV_HP_OUT:   return 2;
    default:                      return 1;
    }
}

/* The amp caps that apply to a widget: its own, or the function group's. */
static uint32_t amp_caps_of(uint8_t node, uint32_t widget_caps, uint32_t param)
{
    uint32_t cap = 0;
    uint8_t from = (widget_caps & HDA_WIDGET_CAP_AMP_OVERRIDE) ? node : g_afg;
    if (verb_get(from, param, &cap) != HDA_OK) {
        return 0;
    }
    return cap;
}

/* Remember an amp that carries the cut, once, for the volume keys. */
static void vol_amp_add(uint8_t node, uint32_t cap)
{
    for (int i = 0; i < g_vol_n; i++) {
        if (g_vol_node[i] == node) {
            return;
        }
    }
    if (g_vol_n < HDA_MAX_VOL_AMPS) {
        g_vol_node[g_vol_n] = node;
        g_vol_cap[g_vol_n] = cap;
        g_vol_n++;
    }
}

/* The SET_AMP_GAIN_MUTE payload for a volume amp at the current level: output,
 * both channels, mute bit, gain. */
static uint32_t vol_amp_payload(uint32_t cap)
{
    if (g_muted) {
        return 0xB000u | 0x80u;
    }
    return 0xB000u | hda_output_gain_at(cap, g_atten_db);
}

/* Power, select and unmute every widget from the DAC to the pin. Amps sit at
 * 0 dB except one, which takes the whole output cut. An amp with no gain steps
 * is only a mute switch: it is unmuted and the cut goes on to the next one, or
 * a path whose DAC has no amp of its own would play at full volume. */
static void path_program(int len)
{
    int cut_done = 0;

    /* From the DAC end, so the cut lands on the DAC's amp when it has one. */
    for (int i = len - 1; i >= 0; i--) {
        uint8_t node = g_path[i];
        uint32_t caps = 0;

        hda_codec_verb(g_codec, node, HDA_VERB_SET_POWER_STATE | 0x00, NULL);
        if (verb_get(node, HDA_PARAM_AUDIO_WIDGET_CAP, &caps) != HDA_OK) {
            continue;
        }
        uint32_t type = HDA_WIDGET_TYPE(caps);

        /* A mixer has no selection: every input is summed, so the one in use is
         * chosen by unmuting it instead. */
        if (g_path_conns[i] > 1 && type != HDA_WIDGET_MIXER) {
            hda_codec_verb(g_codec, node,
                           HDA_VERB_SET_CONNECT_SEL | g_path_sel[i], NULL);
        }
        if ((caps & HDA_WIDGET_CAP_IN_AMP) && g_path_conns[i] > 0 &&
            type != HDA_WIDGET_PIN_COMPLEX) {
            uint32_t cap = amp_caps_of(node, caps, HDA_PARAM_IN_AMP_CAP);
            hda_codec_verb(g_codec, node, HDA_VERB_SET_AMP_GAIN_MUTE | 0x7000u |
                           ((uint32_t)g_path_sel[i] << 8) | HDA_AMPCAP_OFFSET(cap),
                           NULL);
        }
        if (caps & HDA_WIDGET_CAP_OUT_AMP) {
            uint32_t cap = amp_caps_of(node, caps, HDA_PARAM_OUT_AMP_CAP);
            if (cap != 0) {
                uint32_t payload;
                if (!cut_done && HDA_AMPCAP_NUM_STEPS(cap) != 0) {
                    payload = vol_amp_payload(cap);
                    vol_amp_add(node, cap);
                    cut_done = 1;
                } else {
                    payload = 0xB000u | HDA_AMPCAP_OFFSET(cap);
                }
                hda_codec_verb(g_codec, node,
                               HDA_VERB_SET_AMP_GAIN_MUTE | payload, NULL);
            }
        }
    }
}

/*
 * Route one output pin and switch it on: a path to `want` if the wiring has
 * one (0 = any DAC), else to whichever DAC it can reach. Returns the DAC used,
 * 0 if none.
 */
#define HDA_MAX_PINS 16
static uint8_t output_enable(uint8_t pin, uint32_t cfg, uint32_t pcap, uint8_t want)
{
    int len = want != 0 ? path_to_dac(pin, 0, want) : 0;
    if (len == 0) {
        len = path_to_dac(pin, 0, 0);
    }
    if (len == 0) {
        return 0;
    }
    uint8_t dac = g_path[len - 1];
    path_program(len);

    /* Tell the converter what the controller will feed it, and which stream
     * tag to listen on. Both halves are required: a DAC with a format but
     * no stream tag ignores the link entirely. Two DACs on one tag both play
     * it, which is how a second pin that cannot share a DAC still sounds. */
    hda_codec_verb(g_codec, dac,
                   HDA_VERB_SET_CONVERTER_FORMAT | HDA_FMT_48K_16BIT_STEREO,
                   NULL);
    hda_codec_verb(g_codec, dac,
                   HDA_VERB_SET_STREAM_CHANNEL | (HDA_STREAM_TAG << 4) | 0,
                   NULL);

    hda_codec_verb(g_codec, pin,
                   HDA_VERB_SET_PIN_WIDGET_CONTROL | HDA_PIN_CTL_OUT_ENABLE |
                   (HDA_PINCFG_DEVICE(cfg) == HDA_PINCFG_DEV_HP_OUT
                        ? HDA_PIN_CTL_HP_ENABLE : 0u),
                   NULL);
    /* External amplifier power-down is active-low on the pins that have
     * it; without this a laptop's speakers stay silent while every
     * register reads correct. */
    if (pcap & HDA_PINCAP_EAPD) {
        hda_codec_verb(g_codec, pin, HDA_VERB_SET_EAPD_BTL | 0x02, NULL);
    }
    return dac;
}

static int codec_setup(void)
{
    uint32_t r;

    /* Node 0's subordinate-node list names the function groups. */
    if (verb_get(0, HDA_PARAM_NODE_COUNT, &r) != HDA_OK) {
        return HDA_ETIMEDOUT;
    }
    int fg_start = (int)((r >> 16) & 0xFF);
    int fg_count = (int)(r & 0xFF);

    g_afg = 0;
    for (int n = fg_start; n < fg_start + fg_count && n < 256; n++) {
        if (verb_get((uint8_t)n, HDA_PARAM_FUNC_TYPE, &r) != HDA_OK) {
            continue;
        }
        if ((r & 0xFF) == HDA_FUNC_TYPE_AUDIO) {
            g_afg = (uint8_t)n;
            break;
        }
    }
    if (g_afg == 0) {
        return HDA_ENOOUT;
    }

    /* The AFG's subordinate nodes are the widgets. */
    if (verb_get(g_afg, HDA_PARAM_NODE_COUNT, &r) != HDA_OK) {
        return HDA_ETIMEDOUT;
    }
    int w_start = (int)((r >> 16) & 0xFF);
    int w_count = (int)(r & 0xFF);

    /* Power the function group up before asking it for anything that depends
     * on it: a codec parked in D3 accepts the verbs and produces no sound. */
    hda_codec_verb(g_codec, g_afg, HDA_VERB_SET_POWER_STATE | 0x00, NULL);

    /* Which board this is, for the fixes some need. The codec's own subsystem
     * id is what Lenovo fills in; the controller's PCI one is the fallback. */
    g_codec_id = 0;
    g_ssid = 0;
    (void)verb_get(0, HDA_PARAM_VENDOR_ID, &g_codec_id);
    (void)hda_codec_verb(g_codec, g_afg, HDA_VERB_GET_SUBSYSTEM_ID, &g_ssid);
    g_quirk = quirk_find(g_codec_id, g_ssid);
    if (g_quirk < 0 && g_dev != NULL) {
        uint32_t r2c = pci_config_read32(g_dev->bus, g_dev->device,
                                         g_dev->function, 0x2C);
        uint32_t pci_ssid = (r2c << 16) | (r2c >> 16);   /* vendor << 16 | device */
        if (quirk_find(g_codec_id, pci_ssid) >= 0) {
            g_ssid = pci_ssid;
            g_quirk = quirk_find(g_codec_id, pci_ssid);
        }
    }
    uint8_t want_dac = g_quirk >= 0 ? g_quirks[g_quirk].dac : 0;

    /* Every output pin, with the configuration a board fix may correct. */
    uint8_t  pins[HDA_MAX_PINS];
    uint32_t cfgs[HDA_MAX_PINS];
    uint32_t pcaps[HDA_MAX_PINS];
    int npins = 0;
    for (int n = w_start; n < w_start + w_count && n < 256 && npins < HDA_MAX_PINS; n++) {
        uint32_t caps, pcap, cfg = 0;
        if (verb_get((uint8_t)n, HDA_PARAM_AUDIO_WIDGET_CAP, &caps) != HDA_OK ||
            HDA_WIDGET_TYPE(caps) != HDA_WIDGET_PIN_COMPLEX ||
            verb_get((uint8_t)n, HDA_PARAM_PIN_CAP, &pcap) != HDA_OK ||
            !(pcap & HDA_PINCAP_OUTPUT)) {
            continue;
        }
        (void)hda_codec_verb(g_codec, (uint8_t)n, HDA_VERB_GET_CONFIG_DEFAULT, &cfg);
        pins[npins]  = (uint8_t)n;
        cfgs[npins]  = hda_quirk_pin_config(g_codec_id, g_ssid, (uint8_t)n, cfg);
        pcaps[npins] = pcap;
        npins++;
    }

    /* The best-ranked output pin that actually has a path to a DAC. */
    g_dac = 0;
    g_pin = 0;
    g_pin2 = 0;
    g_pin_cfg = 0;
    g_vol_n = 0;
    int best = -1;
    int best_rank = 0;
    for (int i = 0; i < npins; i++) {
        int rank = pin_rank(cfgs[i]);
        if (rank > best_rank && path_to_dac(pins[i], 0, 0) != 0) {
            best_rank = rank;
            best = i;
        }
    }
    if (best < 0) {
        return HDA_ENOOUT;
    }
    g_pin = pins[best];
    g_pin_cfg = cfgs[best];
    g_dac = output_enable(g_pin, g_pin_cfg, pcaps[best], want_dac);

    /*
     * Then every other pin of the same kind: a laptop's speakers are often two
     * pins, upper and bass, and one alone sounds thin. They share the first
     * pin's DAC where the wiring allows, so one amp sets the volume of both and
     * one stream feeds both. Only built-in speakers: a headphone jack must not
     * also play just because a speaker does.
     */
    if (HDA_PINCFG_DEVICE(g_pin_cfg) == HDA_PINCFG_DEV_SPEAKER) {
        for (int i = 0; i < npins; i++) {
            if (i == best || pin_rank(cfgs[i]) == 0 ||
                HDA_PINCFG_DEVICE(cfgs[i]) != HDA_PINCFG_DEV_SPEAKER) {
                continue;
            }
            if (output_enable(pins[i], cfgs[i], pcaps[i], g_dac) != 0 && g_pin2 == 0) {
                g_pin2 = pins[i];
            }
        }
    }

    /* The board's own amp sequence goes last, once its pins are powered and
     * routed: it switches on amps that sit behind them. */
    if (g_quirk >= 0) {
        const hda_quirk_t *q = &g_quirks[g_quirk];
        for (uint32_t i = 0; i < q->coef_count; i++) {
            hda_codec_verb(g_codec, q->coef_node, q->coef_verbs[i], NULL);
        }
    }

    return HDA_OK;
}

/* ── Sample buffer, BDL and stream descriptor ──────────────────────────── */

/*
 * Fill the sample buffer with a square wave and return the frequency
 * actually produced. The buffer loops, so the wave has to close on itself:
 * `periods` is rounded to a whole number and the phase is computed from it
 * exactly, which snaps the frequency to a multiple of
 * 48000 / 16384 = ~2.93 Hz. Anything else leaves a partial period at the
 * wrap point, which is an audible click 2.9 times a second.
 *
 * Integer throughout -- every kernel C file compiles -mno-sse and so cannot
 * use a double
 * (see docs/syscall_spec.md §2.4); a square wave needs no trigonometry anyway.
 */
static uint32_t fill_tone(uint32_t freq_hz)
{
    uint32_t periods = (uint32_t)(((uint64_t)freq_hz * HDA_BUF_FRAMES
                                   + HDA_SAMPLE_RATE_HZ / 2)
                                  / HDA_SAMPLE_RATE_HZ);
    if (periods == 0) {
        periods = 1;
    }

    for (uint32_t i = 0; i < HDA_BUF_FRAMES; i++) {
        uint32_t phase = (uint32_t)(((uint64_t)i * periods) % HDA_BUF_FRAMES);
        int16_t s = (phase * 2u < HDA_BUF_FRAMES)
                    ? (int16_t)HDA_TONE_AMPLITUDE
                    : (int16_t)(-HDA_TONE_AMPLITUDE);
        g_buf[i * 2]     = s;
        g_buf[i * 2 + 1] = s;
    }

    return (uint32_t)(((uint64_t)periods * HDA_SAMPLE_RATE_HZ) / HDA_BUF_FRAMES);
}

/*
 * Dice the sample buffer into `entries` equal BDL entries, each asking for a
 * completion interrupt.
 *
 * Never one entry: the spec requires LVI >= 1, so a single-entry list is
 * illegal. Two is what a tone wants -- it also halves the latency between
 * "DMA is running" and the first observable interrupt. Streaming wants
 * HDA_BDL_ENTRIES_PCM, for the latency reason that constant's own comment
 * gives. The buffer and its physical pages are identical either way; only the
 * dicing differs, so this rewrites the list in place and records the count
 * for stream_program() to derive LVI from.
 */
static void bdl_program(uint32_t entries)
{
    uint64_t buf_phys = (uint64_t)(uintptr_t)g_buf;
    uint32_t len = HDA_BUF_BYTES / entries;

    for (uint32_t i = 0; i < entries; i++) {
        g_bdl[i].addr  = buf_phys + (uint64_t)i * len;
        g_bdl[i].len   = len;
        g_bdl[i].flags = HDA_BDL_IOC;
    }
    g_bdl_entries = entries;
}

static int buffers_init(void)
{
    if (g_bdl == NULL) {
        void *p = alloc_pages_contig_owned(PAGE_OWNER_KERNEL, 1);
        if (p == NULL) {
            return HDA_ENOMEM;
        }
        g_bdl = (hda_bdl_entry_t *)p;
    }
    if (g_buf == NULL) {
        void *p = alloc_pages_contig_owned(PAGE_OWNER_KERNEL, HDA_BUF_PAGES);
        if (p == NULL) {
            return HDA_ENOMEM;
        }
        g_buf = (int16_t *)p;
    }

    bdl_program(HDA_BDL_ENTRIES);
    return HDA_OK;
}

/* Reset and reprogram the output stream descriptor. Leaves RUN clear. */
static int stream_program(void)
{
    /* Stop first; SRST is only meaningful on a stopped stream. */
    mmio_w32(sd(HDA_SD_CTL), 0);
    (void)poll_reg(4, sd(HDA_SD_CTL), HDA_SDCTL_RUN, 0);

    /*
     * The stream reset handshake, same shape as the CORB one above and with
     * the same caveat: QEMU completes the reset inside the register write
     * and never shows SRST set, so waiting for it to read back as 1 times
     * out on every boot. Linux tolerates that too (azx_stream_reset()'s
     * bounded loop simply falls through). The wait for it to read back as 0
     * is the one that matters, and it is checked.
     */
    mmio_w32(sd(HDA_SD_CTL), HDA_SDCTL_SRST);
    delay_us(10);
    (void)poll_reg(4, sd(HDA_SD_CTL), HDA_SDCTL_SRST, HDA_SDCTL_SRST);
    mmio_w32(sd(HDA_SD_CTL), 0);
    delay_us(10);
    if (poll_reg(4, sd(HDA_SD_CTL), HDA_SDCTL_SRST, 0) != HDA_OK) {
        return HDA_ETIMEDOUT;
    }

    /* Clear any status the previous run latched, before the new one starts
     * accumulating: BCIS left set from an earlier tone holds INTx asserted,
     * and a stale FIFOE/DESE would be misread as this stream's error. */
    mmio_w8(sd(HDA_SD_STS),
            HDA_SDSTS_BCIS | HDA_SDSTS_FIFOE | HDA_SDSTS_DESE);

    mmio_w32(sd(HDA_SD_CBL), HDA_BUF_BYTES);
    mmio_w16(sd(HDA_SD_LVI), (uint16_t)(g_bdl_entries - 1));
    mmio_w16(sd(HDA_SD_FMT), HDA_FMT_48K_16BIT_STEREO);

    uint64_t bdl_phys = (uint64_t)(uintptr_t)g_bdl;
    mmio_w32(sd(HDA_SD_BDPL), (uint32_t)bdl_phys);
    mmio_w32(sd(HDA_SD_BDPU), (uint32_t)(bdl_phys >> 32));

    /* Stream tag and the per-buffer completion interrupt. The top byte of
     * this dword is SDnSTS; writing zeros there is a no-op on a W1C field,
     * so this does not disturb any latched status. */
    mmio_w32(sd(HDA_SD_CTL),
             ((uint32_t)HDA_STREAM_TAG << HDA_SDCTL_TAG_SHIFT)
             | HDA_SDCTL_IOCE);

    /* Route this descriptor's interrupt to the pin. GIE is the master
     * enable; bit n is stream descriptor n. */
    mmio_w32(HDA_REG_INTCTL, HDA_INTCTL_GIE | (1u << g_stream));
    return HDA_OK;
}

/* ── Interrupt wiring ──────────────────────────────────────────────────── */

static int irq_init(void)
{
    uint8_t pin  = pci_config_read8(g_dev->bus, g_dev->device, g_dev->function,
                                    PCI_OFF_INTERRUPT_PIN);
    uint8_t line = pci_config_read8(g_dev->bus, g_dev->device, g_dev->function,
                                    PCI_OFF_INTERRUPT_LINE);

    if (pin == 0 || line == 0xFF || line > 15) {
        return HDA_ENOIRQ;
    }
    /*
     * INTx is shareable, and this kernel has no shared-IRQ dispatch: one
     * vector, one handler. IRQ0 (PIT), IRQ1 (keyboard) and IRQ2 (the slave
     * cascade) already have owners, so a controller routed onto one of them
     * would have this driver's stub replace theirs. Refuse instead and stay
     * polled -- a silent tone is recoverable, a dead timer is not. QEMU
     * routes HDA to IRQ 11 in practice; the line is read, never assumed.
     */
    if (line <= 2) {
        return HDA_ENOIRQ;
    }

    /* Vector first, unmask second -- the same ordering kernel_main uses for
     * IRQ1/kbd_init(). The other way round, an interrupt arriving in between
     * lands on idt_init()'s default_stub, whose bare iretq sends no EOI and
     * wedges the line for the rest of the boot (see src/pic.c). */
    idt_set_gate(32 + (int)line, (uintptr_t)irq_hda_stub);
    g_irq_line = line;
    if (line >= 8) {
        pic_unmask_irq(2);
    }
    pic_unmask_irq(line);
    return HDA_OK;
}

/*
 * Render into every BDL entry the DMA engine has finished with, up to but not
 * including the one it is reading now.
 *
 * SDnLPIB is the stream's byte position inside the cyclic buffer, so
 * LPIB / HDA_PCM_ENTRY_BYTES is the entry currently being read. Everything
 * from g_pcm_write up to there has been consumed and is free to overwrite;
 * the entry being read is not, and neither is anything ahead of it. Writing
 * the just-consumed entries puts the fill as far from the read head as the
 * buffer allows -- almost a full loop of headroom -- which is what makes a
 * 21 ms slice safe rather than marginal.
 *
 * Catching up in a loop, rather than assuming exactly one entry per
 * interrupt, is what makes a coalesced or missed completion cost one longer
 * render instead of a permanent hole in the output. The loop is bounded by
 * the entry count, so the worst case is the whole buffer once.
 *
 * Runs inside hda_irq_handler() with IF clear, so pcm_mixer_render() sees a
 * stable voice table without taking a lock of its own.
 */
#ifdef AUDIO_PROFILE
/* ── Refill cadence profile ─────────────────────────────────────────────
 *
 * The music song clock counts frames rendered, so the tempo the listener hears
 * is exactly the rate the controller consumes the stream.  This records, per
 * window, the TSC interval between refill interrupts (nominal 21.3 ms), how
 * many entries one interrupt had to catch up, and the effective frame rate
 * against the PIT millisecond clock.  Written with IF clear in the IRQ,
 * printed from hda_pcm_prof_report() in syscall context -- never from the
 * handler, where a serial write would itself delay the next refill. */
#define PCM_PROF_SAMPLES 512u
#define PCM_PROF_WINDOW_MS 10000u

static struct {
    uint32_t dt[PCM_PROF_SAMPLES];   /* TSC cycles between refill IRQs */
    uint32_t n;                      /* samples recorded (<= PCM_PROF_SAMPLES) */
    uint32_t irqs;
    uint32_t catchup_max;            /* most entries one IRQ refilled */
    uint32_t multi;                  /* IRQs that refilled more than one */
    uint32_t start_ms, start_refills;
    uint64_t start_tsc, last_tsc;
    uint32_t start_underruns;
    int      have_last;
    int      open;
    /* Independent clock: the CMOS RTC (host-driven, 1 s resolution) against
     * the PIT ms since the stream first reported, to tell a fast DAC from a
     * PIT that lost ticks. */
    uint64_t origin_rtc;
    uint32_t origin_ms;
    int      origin_set;
} g_prof;

static uint64_t prof_rtc_s(void)
{
    struct rtc_time t;

    return rtc_read(&t) == 0 ? rtc_to_unix(&t) : 0;
}

static inline uint64_t prof_tsc(void)
{
    uint32_t lo, hi;

    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

/* Start a window at `now_ms` with every baseline taken at the same instant
 * (call with IF clear), so the rate is not skewed by their skew.  A stream
 * start has no clock to hand: open=0 defers the baseline to the first report
 * call. */
static void pcm_prof_reset(uint32_t now_ms, int open)
{
    g_prof.n = g_prof.irqs = g_prof.catchup_max = g_prof.multi = 0;
    g_prof.start_refills   = g_pcm_refills;
    g_prof.start_underruns = g_pcm_underruns;
    g_prof.start_tsc       = prof_tsc();
    g_prof.start_ms        = now_ms;
    g_prof.open            = open;
}

static void pcm_prof_irq(uint32_t refilled)
{
    uint64_t now = prof_tsc();

    if (g_prof.have_last && g_prof.n < PCM_PROF_SAMPLES)
        g_prof.dt[g_prof.n++] = (uint32_t)(now - g_prof.last_tsc);
    g_prof.last_tsc  = now;
    g_prof.have_last = 1;
    g_prof.irqs++;
    if (refilled > g_prof.catchup_max)
        g_prof.catchup_max = refilled;
    if (refilled > 1)
        g_prof.multi++;
}

static uint32_t isqrt64(uint64_t v)
{
    uint64_t r = 0, bit = 1ull << 62;

    while (bit > v)
        bit >>= 2;
    while (bit) {
        if (v >= r + bit) {
            v -= r + bit;
            r = (r >> 1) + bit;
        } else {
            r >>= 1;
        }
        bit >>= 2;
    }
    return (uint32_t)r;
}

void hda_pcm_prof_report(uint32_t now_ms)
{
    if (!g_streaming)
        return;
    if (!g_prof.open) {
        uint64_t f = irq_save();

        pcm_prof_reset(now_ms, 1);
        irq_restore(f);
        if (!g_prof.origin_set) {
            g_prof.origin_rtc = prof_rtc_s();
            g_prof.origin_ms  = now_ms;
            g_prof.origin_set = 1;
        }
        return;
    }
    uint32_t span_ms = now_ms - g_prof.start_ms;

    if (span_ms < PCM_PROF_WINDOW_MS)
        return;

    uint64_t flags = irq_save();
    uint64_t span_cyc = prof_tsc() - g_prof.start_tsc;
    uint32_t n = g_prof.n, irqs = g_prof.irqs, catchup = g_prof.catchup_max;
    uint32_t multi = g_prof.multi;
    uint32_t refills = g_pcm_refills - g_prof.start_refills;
    uint32_t under = g_pcm_underruns - g_prof.start_underruns;
    uint32_t dt_min = 0xFFFFFFFFu, dt_max = 0;
    uint64_t sum = 0, sq = 0;

    for (uint32_t i = 0; i < n; i++) {
        uint32_t d = g_prof.dt[i];

        sum += d;
        if (d < dt_min) dt_min = d;
        if (d > dt_max) dt_max = d;
    }
    uint32_t mean = n ? (uint32_t)(sum / n) : 0;

    for (uint32_t i = 0; i < n; i++) {
        int64_t e = (int64_t)g_prof.dt[i] - (int64_t)mean;

        sq += (uint64_t)(e * e);
    }
    pcm_prof_reset(now_ms, 1);
    irq_restore(flags);

    if (n == 0 || span_cyc == 0)
        return;

    /* cycles -> us, from the same window's PIT time. */
    uint64_t cyc_per_ms = span_cyc / span_ms;
    uint32_t us = (uint32_t)(cyc_per_ms ? cyc_per_ms : 1);   /* cycles per ms; x1000/us -> us */
    uint32_t sd = isqrt64(sq / n);

    serial_print("HDAPROF irq: n=");
    serial_print_dec(irqs);
    serial_print(" dt min/avg/max=");
    serial_print_dec((uint32_t)((uint64_t)dt_min * 1000 / us));
    serial_print("/");
    serial_print_dec((uint32_t)((uint64_t)mean * 1000 / us));
    serial_print("/");
    serial_print_dec((uint32_t)((uint64_t)dt_max * 1000 / us));
    serial_print(" us  sd=");
    serial_print_dec((uint32_t)((uint64_t)sd * 1000 / us));
    serial_print(" us  catchup max=");
    serial_print_dec(catchup);
    serial_print(" multi=");
    serial_print_dec(multi);
    serial_print(" fifoe=");
    serial_print_dec(under);
    serial_print("\nHDAPROF rate: ");
    serial_print_dec((uint32_t)((uint64_t)refills * HDA_PCM_ENTRY_FRAMES * 1000 / span_ms));
    serial_print(" Hz over ");
    serial_print_dec(span_ms);
    serial_print(" ms (nominal 48000)  tsc=");
    serial_print_dec((uint32_t)(cyc_per_ms));
    serial_print(" cyc/ms\nHDAPROF clocks: since first report pit=");
    serial_print_dec(now_ms - g_prof.origin_ms);
    serial_print(" ms  rtc=");
    {
        uint64_t r = prof_rtc_s();

        serial_print_dec(r && g_prof.origin_rtc ? (uint32_t)(r - g_prof.origin_rtc) : 0);
    }
    serial_print(" s (+-1)\n");
}
#else
#define pcm_prof_irq(n)         ((void)0)
#define pcm_prof_reset(ms, op)  ((void)0)
#endif

static void pcm_refill(void)
{
    uint32_t lpib    = mmio_r32(sd(HDA_SD_LPIB));
    uint32_t playing = (lpib / HDA_PCM_ENTRY_BYTES) % HDA_BDL_ENTRIES_PCM;

    for (uint32_t guard = 0; guard < HDA_BDL_ENTRIES_PCM; guard++) {
        if (g_pcm_write == playing) {
            break;
        }
        int16_t *slice = g_buf + (size_t)g_pcm_write
                                 * (HDA_PCM_ENTRY_BYTES / sizeof(int16_t));
        pcm_mixer_render(slice, HDA_PCM_ENTRY_FRAMES);
        g_pcm_write = (g_pcm_write + 1) % HDA_BDL_ENTRIES_PCM;
        g_pcm_refills++;
    }
}

void hda_irq_handler(void)
{
    g_irq_entries++;
    if (g_bar != NULL) {
        uint32_t ints = mmio_r32(HDA_REG_INTSTS);
        if (ints & (1u << g_stream)) {
            uint8_t sts = mmio_r8(sd(HDA_SD_STS));

            g_stream_err |= (uint8_t)(sts & (HDA_SDSTS_FIFOE | HDA_SDSTS_DESE));

            /* Clear what was set, through the byte register -- the only
             * access that can (see HDA_SD_STS's comment in hda.h). This is
             * what deasserts the controller's level-triggered INTx line; a
             * clear that misses means this handler is re-entered forever. */
            mmio_w8(sd(HDA_SD_STS),
                    (uint8_t)(sts & (HDA_SDSTS_BCIS | HDA_SDSTS_FIFOE
                                     | HDA_SDSTS_DESE)));
            g_irq_count++;

            /*
             * Streaming mode's refill (SCRUM-212). Deliberately *after* the
             * status clear: that write is what deasserts the level-triggered
             * INTx line, and the mixing below is by far the longest thing
             * this handler does. Clearing first keeps the line down for the
             * whole render rather than holding it asserted throughout.
             */
            if (g_streaming) {
                if (sts & HDA_SDSTS_FIFOE) {
                    /* The controller reached a slice the mixer had not
                     * written in time. Counted rather than ignored: it is the
                     * only failure a too-slow render can produce, and
                     * hda_pcm_underruns() is what asserts it does not happen.
                     */
                    g_pcm_underruns++;
                }
                uint32_t before = g_pcm_refills;

                pcm_refill();
                g_pcm_last_refill_ms = g_tick_ms;
                pcm_prof_irq(g_pcm_refills - before);
            }
        }
        /* A call with our bit clear is somebody else's shared interrupt.
         * Nothing to do -- but the EOI below still has to happen, because
         * the PIC set an in-service bit either way. */
    }

    if (g_irq_line != 0xFF) {
        pic_send_EOI(g_irq_line);
    }
}

/* ── Public API ────────────────────────────────────────────────────────── */

int hda_init(void)
{
    g_present = 0;

    int rc = controller_find();
    if (rc != HDA_OK) {
        return rc;
    }

    uint16_t gcap = mmio_r16(HDA_REG_GCAP);
    if (gcap == 0xFFFF || HDA_GCAP_OSS(gcap) == 0) {
        /* All-ones means the BAR window is not decoding; no output stream
         * means there is nothing this driver could ever do with it. */
        return HDA_ENODEV;
    }
    /* Output descriptors follow the input ones in the register block. */
    g_stream = (uint8_t)HDA_GCAP_ISS(gcap);

    rc = controller_reset();
    if (rc != HDA_OK) {
        return rc;
    }

    rc = codec_detect();
    if (rc != HDA_OK) {
        return rc;
    }

    rc = rings_init();
    if (rc != HDA_OK) {
        return rc;
    }

    /* hda_codec_verb() refuses to run until the driver calls itself
     * present, and codec_setup() is nothing but verbs. */
    g_present = 1;

    rc = codec_setup();
    if (rc != HDA_OK) {
        g_present = 0;
        return rc;
    }

    rc = buffers_init();
    if (rc != HDA_OK) {
        g_present = 0;
        return rc;
    }

    rc = stream_program();
    if (rc != HDA_OK) {
        g_present = 0;
        return rc;
    }

    rc = irq_init();
    if (rc != HDA_OK) {
        /* Everything except completion interrupts still works; a caller can
         * poll hda_stream_position(). Report it and keep the controller. */
        serial_print("hda: no usable INTx line, completion IRQ disabled\n");
    }

    return HDA_OK;
}

int hda_present(void)
{
    return g_present;
}

int hda_play_tone(uint32_t freq_hz, uint32_t dur_ms)
{
    if (!g_present || g_buf == NULL) {
        return HDA_ENODEV;
    }
    if (freq_hz < HDA_MIN_HZ || freq_hz > HDA_MAX_HZ) {
        return HDA_EINVAL;
    }

    /* Fill before the stream is touched: the DMA engine is stopped by
     * stream_program()'s reset, so there is no window where the controller
     * reads a half-written buffer. */
    uint32_t actual = fill_tone(freq_hz);

    uint64_t flags = irq_save();

    g_playing = 0;
    g_stream_err = 0;
    /* Take the stream back from streaming mode, if it had it, and restore the
     * tone's own BDL split. Each mode programs its own layout on entry, so
     * neither has to undo the other's on exit (SCRUM-212). */
    g_streaming = 0;
    bdl_program(HDA_BDL_ENTRIES);
    int rc = stream_program();
    if (rc != HDA_OK) {
        irq_restore(flags);
        return rc;
    }

    mmio_w32(sd(HDA_SD_CTL),
             ((uint32_t)HDA_STREAM_TAG << HDA_SDCTL_TAG_SHIFT)
             | HDA_SDCTL_IOCE | HDA_SDCTL_RUN);

    g_tone_hz    = actual;
    g_timed      = (dur_ms != 0);
    g_deadline_ms = kernel_get_ticks_ms() + dur_ms;
    g_playing    = 1;

    irq_restore(flags);
    return HDA_OK;
}

void hda_stop(void)
{
    if (!g_present) {
        return;
    }
    uint64_t flags = irq_save();
    mmio_w32(sd(HDA_SD_CTL), 0);
    g_playing = 0;
    g_timed = 0;
    g_streaming = 0;
    irq_restore(flags);
}

int hda_is_playing(void)
{
    return g_playing;
}

uint32_t hda_tone_hz(void)
{
    return g_tone_hz;
}

/* ── Streaming (PCM) mode ──────────────────────────────────────────────── */

int hda_pcm_start(void)
{
    g_pcm_last_refill_ms = g_tick_ms;

    if (!g_present || g_buf == NULL) {
        return HDA_ENODEV;
    }

    /*
     * Prefill the whole buffer before the DMA engine is pointed at it. The
     * stream is stopped by stream_program()'s reset, so there is no window in
     * which the controller reads a half-written slice -- and because
     * pcm_mixer_render() writes every frame it is given, this also guarantees
     * the buffer holds no leftovers from a previous tone. With no voices
     * started yet that fill is silence, which is exactly what should be
     * playing until something starts.
     */
    pcm_mixer_render(g_buf, HDA_BUF_FRAMES);

    uint64_t flags = irq_save();

    g_playing       = 0;
    g_streaming     = 0;   /* not yet: pcm_refill() must not run mid-setup */
    g_stream_err    = 0;
    g_pcm_refills   = 0;
    g_pcm_underruns = 0;

    bdl_program(HDA_BDL_ENTRIES_PCM);
    int rc = stream_program();
    if (rc != HDA_OK) {
        irq_restore(flags);
        return rc;
    }

    /*
     * The refill cursor starts at entry 0 while the DMA engine starts there
     * too, so the first completion interrupt finds them one apart and renders
     * exactly the entry just consumed. Every entry already holds valid
     * samples from the prefill above, so nothing is played before it is
     * written even on the first loop.
     */
    g_pcm_write = 0;
#ifdef AUDIO_PROFILE
    g_prof.have_last = 0;
    g_prof.origin_set = 0;
#endif
    pcm_prof_reset(0, 0);

    mmio_w32(sd(HDA_SD_CTL),
             ((uint32_t)HDA_STREAM_TAG << HDA_SDCTL_TAG_SHIFT)
             | HDA_SDCTL_IOCE | HDA_SDCTL_RUN);

    /* No deadline: a mixed stream ends when its voices do, not on a timer, so
     * hda_tick() has nothing to do here (it only acts on g_timed). */
    g_timed     = 0;
    g_tone_hz   = 0;
    g_playing   = 1;
    g_streaming = 1;

    irq_restore(flags);
    return HDA_OK;
}

void hda_pcm_stop(void)
{
    if (!g_present) {
        return;
    }
    uint64_t flags = irq_save();
    mmio_w32(sd(HDA_SD_CTL), 0);
    g_streaming = 0;
    g_playing   = 0;
    g_timed     = 0;
    irq_restore(flags);
}

int hda_pcm_is_streaming(void)
{
    return g_streaming;
}

uint32_t hda_pcm_refills(void)
{
    return g_pcm_refills;
}

uint32_t hda_pcm_underruns(void)
{
    return g_pcm_underruns;
}

void hda_tick(uint32_t now_ms)
{
    /* Runs inside irq0_handler() with IF clear, so nothing interleaves. */
    if (g_playing && g_timed && (int32_t)(now_ms - g_deadline_ms) >= 0) {
        mmio_w32(sd(HDA_SD_CTL), 0);
        g_playing = 0;
        g_timed = 0;
    }

    /*
     * The stream must not depend on INTx arriving. The PCI Interrupt Line
     * register is firmware's note about an 8259 routing a UEFI machine may never
     * have set up, so a line can look valid and still never fire. An entry is
     * ~21 ms and the buffer holds 16, so this much silence from the IRQ still
     * leaves most of the buffer ahead of the read head. A healthy IRQ keeps
     * resetting the clock, so this never runs and the render stays in its handler.
     */
    g_tick_ms = now_ms;
    if (g_streaming &&
        (uint32_t)(now_ms - g_pcm_last_refill_ms) >= HDA_PCM_POLL_MS) {
        pcm_refill();
        g_pcm_last_refill_ms = now_ms;
    }
}

/* ── Introspection ─────────────────────────────────────────────────────── */

uint32_t hda_reg_read32(uint32_t off) { return g_bar ? mmio_r32(off) : 0; }
uint16_t hda_reg_read16(uint32_t off) { return g_bar ? mmio_r16(off) : 0; }
uint8_t  hda_reg_read8 (uint32_t off) { return g_bar ? mmio_r8(off)  : 0; }

uint32_t hda_sd_read32(uint32_t off) { return g_bar ? mmio_r32(sd(off)) : 0; }
uint16_t hda_sd_read16(uint32_t off) { return g_bar ? mmio_r16(sd(off)) : 0; }

uint8_t hda_sd_status(void)
{
    return g_bar ? mmio_r8(sd(HDA_SD_STS)) : 0;
}

uint64_t hda_bar_base(void)   { return g_bar_base; }
uint8_t  hda_codec_addr(void) { return g_codec; }
uint8_t  hda_dac_node(void)   { return g_dac; }
uint8_t  hda_pin_node(void)   { return g_pin; }
uint8_t  hda_stream_index(void) { return g_stream; }
uint8_t  hda_irq_line(void)   { return g_irq_line; }
uint32_t hda_pin_config(void) { return g_pin_cfg; }
uint32_t hda_codec_vendor(void) { return g_present ? g_codec_id : 0; }
uint32_t hda_codec_ssid(void)   { return g_present ? g_ssid : 0; }
uint8_t  hda_pin2_node(void)    { return g_pin2; }
int      hda_board_quirk(void)  { return g_present && g_quirk >= 0; }

/* ── Master volume ─────────────────────────────────────────────────────── */

static void volume_apply(void)
{
    if (!g_present) {
        return;
    }
    for (int i = 0; i < g_vol_n; i++) {
        hda_codec_verb(g_codec, g_vol_node[i],
                       HDA_VERB_SET_AMP_GAIN_MUTE | vol_amp_payload(g_vol_cap[i]),
                       NULL);
    }
}

void hda_volume_step(int louder)
{
    uint32_t a = g_atten_db;
    if (louder) {
        a = a > HDA_VOLUME_STEP_DB ? a - HDA_VOLUME_STEP_DB : 0;
    } else {
        a += HDA_VOLUME_STEP_DB;
        if (a > HDA_VOLUME_MAX_ATTEN_DB) {
            a = HDA_VOLUME_MAX_ATTEN_DB;
        }
    }
    /* Either key unmutes, as it does on every OS: pressing volume and hearing
     * nothing reads as broken. */
    g_atten_db = a;
    g_muted = 0;
    volume_apply();
}

void hda_volume_mute_toggle(void)
{
    g_muted = !g_muted;
    volume_apply();
}

uint32_t hda_volume_atten_db(void) { return g_atten_db; }
int      hda_volume_muted(void)    { return g_muted; }

#ifdef TESTING
void hda_test_set_irq_enabled(int on)
{
    static uint32_t saved;
    if (!on) {
        saved = mmio_r32(HDA_REG_INTCTL);
        mmio_w32(HDA_REG_INTCTL, 0);
    } else {
        mmio_w32(HDA_REG_INTCTL, saved);
    }
}
#endif

uint64_t hda_corb_phys(void) { return (uint64_t)(uintptr_t)g_corb; }
uint64_t hda_rirb_phys(void) { return (uint64_t)(uintptr_t)g_rirb; }
uint64_t hda_bdl_phys(void)  { return (uint64_t)(uintptr_t)g_bdl; }
uint64_t hda_buf_phys(void)  { return (uint64_t)(uintptr_t)g_buf; }

uint32_t hda_stream_position(void)
{
    return g_bar ? mmio_r32(sd(HDA_SD_LPIB)) : 0;
}

uint32_t hda_irq_count(void)    { return g_irq_count; }
uint32_t hda_irq_entries(void)  { return g_irq_entries; }
uint8_t  hda_stream_errors(void) { return g_stream_err; }

void hda_dump(void)
{
    if (!g_present) {
        serial_print("hda: not present\n");
        return;
    }

    uint16_t gcap = mmio_r16(HDA_REG_GCAP);
    serial_print("hda: bar=0x");
    serial_print_hex64(g_bar_base);
    serial_print(" version ");
    serial_print_dec(mmio_r8(HDA_REG_VMAJ));
    serial_print(".");
    serial_print_dec(mmio_r8(HDA_REG_VMIN));
    serial_print(" oss=");
    serial_print_dec(HDA_GCAP_OSS(gcap));
    serial_print(" iss=");
    serial_print_dec(HDA_GCAP_ISS(gcap));
    serial_print("\n");

    serial_print("hda: codec=");
    serial_print_dec(g_codec);
    serial_print(" afg=");
    serial_print_dec(g_afg);
    serial_print(" dac=");
    serial_print_dec(g_dac);
    serial_print(" pin=");
    serial_print_dec(g_pin);
    serial_print(" statests=0x");
    serial_print_hex(mmio_r16(HDA_REG_STATESTS));
    serial_print("\n");

    serial_print("hda: stream=");
    serial_print_dec(g_stream);
    serial_print(" irq=");
    if (g_irq_line == 0xFF) {
        serial_print("none");
    } else {
        serial_print_dec(g_irq_line);
    }
    serial_print(" corb=0x");
    serial_print_hex64((uint64_t)(uintptr_t)g_corb);
    serial_print(" rirb=0x");
    serial_print_hex64((uint64_t)(uintptr_t)g_rirb);
    serial_print("\n");

    serial_print("hda: bdl=0x");
    serial_print_hex64((uint64_t)(uintptr_t)g_bdl);
    serial_print(" buf=0x");
    serial_print_hex64((uint64_t)(uintptr_t)g_buf);
    serial_print(" cbl=");
    serial_print_dec(mmio_r32(sd(HDA_SD_CBL)));
    serial_print("\n");
}
