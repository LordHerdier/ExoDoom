# Driver: Intel High Definition Audio (CORB/RIRB + stream DMA)

**Files:** `src/hda.c`, `src/hda.h` **Status:** ✅ Complete (SCRUM-210)
**Last updated:** 25 Sep 2026

---

## Table of Contents

1. [Purpose](#1-purpose)
2. [Hardware background](#2-hardware-background)
3. [Controller bring-up](#3-controller-bring-up)
4. [CORB / RIRB: talking to the codec](#4-corb--rirb-talking-to-the-codec)
5. [The codec walk](#5-the-codec-walk)
6. [Stream DMA: BDL and the stream descriptor](#6-stream-dma-bdl-and-the-stream-descriptor)
7. [The completion interrupt](#7-the-completion-interrupt)
8. [API reference](#8-api-reference)
9. [Testing](#9-testing)
10. [Design decisions and gotchas](#10-design-decisions-and-gotchas)
11. [Where the samples come from](#11-where-the-samples-come-from)
12. [Streaming mode: the software mixer](#12-streaming-mode-the-software-mixer)
    (12.12: [audio timing profile](#1212-audio-timing-profile-audio_profile1))

---

## 1. Purpose

Before this ticket the kernel's entire audio capability was the PC speaker
(`src/speaker.c`, SCRUM-98): one square-wave voice, one bit of output, driven
by PIT channel 2. That is enough for Doom's SFX-as-beeps mapping
(`src/doom_sfx_tone.c`) and nothing else — no PCM, no mixing, no sample data.

HDA is the audio controller that still exists on real x86 hardware. SB16 is
ISA and effectively extinct; AC'97 is nearly so. QEMU emulates HDA as
`-device intel-hda`, so one driver covers both CI and metal. It also masters
its own DMA off a buffer descriptor list, which means there is no 8237-style
DMA controller to build first — the original SB16 plan's largest hidden
dependency.

What this driver does: find the controller on the PCI bus, reset it, stand up
the CORB/RIRB command ring, walk the codec for an output converter and an
output pin, unmute them, and play a synthesized square-wave tone out of a
64 KiB cyclic buffer by DMA, with buffer completion signalled through the
controller's legacy PCI interrupt line.

What it deliberately does not do: expose anything to ring 3. There is no
`exo_sound_pcm` and no HDA ownership binding — those are separate tickets this
one unblocks. Like `src/pci.c`, `src/ata.c` and `src/speaker.c`, this file has
no notion of a caller.

---

## 2. Hardware background

HDA is three pieces of hardware with three different access mechanisms, and
keeping them straight is most of what makes the driver readable.

| Piece | What it is | How software reaches it |
|---|---|---|
| **Controller** | A PCI function, class `0x0403`. BAR 0 is a memory-mapped register block (16 KiB on QEMU's ICH6). | Ordinary MMIO loads/stores, once `src/pci.c` has sized and mapped the BAR. |
| **Codec** | A separate chip on the HDA serial link. Holds the DACs, amplifiers and physical jacks as a tree of *widgets*. | Not memory-mapped at all. Software sends 4-byte **verbs** through the controller's CORB ring and reads replies from its RIRB ring — both of which are DMA buffers in ordinary system memory. |
| **Stream** | A DMA engine in the controller's register block, one *stream descriptor* per stream. | Programmed through MMIO, but the data it moves is named by a **BDL** (buffer descriptor list) in system memory. |

Two consequences worth internalising:

- **Every codec operation is asynchronous and goes through RAM.** There is no
  "codec register" to poke. A verb is a dword written into a ring the
  controller reads by DMA; its answer is a pair of dwords the controller
  writes into another ring by DMA.
- **Stream descriptors are not symmetric.** Input streams occupy the first
  `GCAP.ISS` descriptor slots and output streams follow them, so the first
  *output* descriptor index is `GCAP.ISS` — 4 on QEMU. Hardcoding 0 addresses
  a capture stream.

Everything the controller touches by DMA — CORB, RIRB, BDL, samples — comes
from `alloc_pages_contig_owned()` (`src/page_alloc.c`), never `kmalloc`: the
bump allocator is finished once `page_alloc_init()` has run (see `docs/memory.md` §5),
and the BDL names *physical* addresses, so the pages have to be contiguous.
The kernel map is an identity map, so the pointer the driver writes through is
the address the controller is given.

---

## 3. Controller bring-up

`hda_init()` runs from `kernel_main` right after `pci_init()`/`pci_dump()`,
ahead of the `TESTING` branch like every other driver a KUnit suite drives.

```
pci_find_class(0x04, 0x03)      -> the controller's pci_device_t
pci_bar_read(dev, 0, &bar)      -> size and decode BAR 0
pci_bar_assign(...) if base==0  -> only if firmware left it unprogrammed
pci_enable_device(dev)          -> bus master + memory space
pci_bar_map(&bar)               -> identity-map the window, PCD (uncached)
```

Bus mastering is not optional here: the controller reads the BDL and the
sample buffer itself. Without it every register still reads back correct and
nothing ever plays — which is why `tests/kernel/test_hda_k.c` asserts the
command register bit directly rather than trusting `pci_enable_device()`.

Then the reset, per HDA 1.0a §4.2.2:

1. Stop `INTCTL`, `CORBCTL`, `RIRBCTL` so no DMA engine is mid-transfer.
2. Clear `GCTL.CRST`, poll until it reads 0.
3. Set `GCTL.CRST`, poll until it reads 1.
4. **Wait at least 521 µs** (25 link frames) before reading `STATESTS`.

Step 4 is correctness, not politeness: codecs report themselves in `STATESTS`
during that window, and reading it early finds an empty link on hardware that
is merely slow — indistinguishable from having no codec at all. `STATESTS` is
then a bitmap of codec addresses, and the driver takes the lowest set bit.

Every poll loop in the file is bounded (`HDA_POLL_TRIES`) and returns
`HDA_ETIMEDOUT`. `hda_init()` is on the boot path; a controller that never
answers must cost a diagnostic line, not a hung CI boot. `kernel_main` treats
the whole call as soft-fail, the same way it treats `ata_init()`.

---

## 4. CORB / RIRB: talking to the codec

Two rings, 256 entries each, one page apiece out of a single two-page
contiguous allocation. CORB entries are 4 bytes (a verb), RIRB entries are 8
(a response plus a response-extension dword saying which codec answered).

A verb is:

```
 31..28   27..20        19..0
 codec    widget node   verb id + payload
```

The verb field is split two ways depending on the verb: 12 bits of id and 8 of
payload (`GET_PARAMETER` = `0xF00`, so `0xF0000 | param`), or 4 bits of id and
16 of payload (`SET_CONVERTER_FORMAT` = `0x2`, so `0x20000 | format`). The
`HDA_VERB_*` constants in `src/hda.h` are pre-shifted into position, so a call
site is just `HDA_VERB_x | payload`.

`hda_codec_verb()` sends one and waits for its answer:

1. Clear `RIRBSTS` (see the gotcha below — this is load-bearing).
2. Write the verb at `CORB[(wp + 1) % 256]`, then publish the new `CORBWP`.
3. Poll `RIRBWP` until it differs from the driver's read pointer.
4. Read the response dword; clear `RIRBSTS`.

**Responses are polled, not interrupt-driven** (`RIRBCTL.RINTCTL` stays
clear). A verb round trip is synchronous by nature, and `hda_codec_verb()` is
called from `hda_init()` with interrupts possibly off. The interrupt this
driver does take is the stream completion one, which is genuinely
asynchronous.

---

## 5. The codec walk

Widgets form a two-level tree, discovered entirely through
`GET_PARAMETER`:

```
node 0 (root)
  param 0x04 NODE_COUNT  -> [start, count) of function groups
  function group node
    param 0x05 FUNC_TYPE   -> 0x01 = audio function group
    param 0x04 NODE_COUNT  -> [start, count) of widgets
    widget node
      param 0x09 AUDIO_WIDGET_CAP, bits 23:20 -> type
                               0x0 = audio output (DAC)
                               0x4 = pin complex
      param 0x0C PIN_CAP, bit 4 -> pin can do output
      param 0x12 OUT_AMP_CAP    -> amp step count, for the gain
```

The driver records the first DAC and the first output-capable pin. On QEMU's
`hda-output` codec that is node 2 and node 3, under function group node 1.

It then configures them:

| Verb | Value | Why |
|---|---|---|
| `SET_POWER_STATE` (`0x705`) | `0x00` (D0) | A codec parked in D3 accepts every verb below and produces no sound. |
| `SET_CONVERTER_FORMAT` (`0x2`) | `0x0011` | 48 kHz, 16-bit, 2 channels. Must match `SDnFMT`. |
| `SET_CONVERTER_STREAM_CHANNEL` (`0x706`) | `(tag << 4) \| 0` | Binds the DAC to stream tag 1. Without it the DAC ignores the link entirely, format or no format. |
| `SET_AMP_GAIN_MUTE` (`0x3`) | `0xB000 \| gain` | Output amp, both channels, unmuted. `gain` is the widget's own maximum, i.e. `OUT_AMP_CAP`'s **step count** (bits 14:8) — *not* the step-size field next to it at bits 22:16. A hardcoded value is either inaudible or clipped depending on the codec. Skipped for a widget that advertises no output amp. |
| `SET_PIN_WIDGET_CONTROL` (`0x707`) | `0x40` | Enables output on the pin. |
| `SET_EAPD_BTL` (`0x70C`) | `0x02` | External amplifier power-down is active-low; without it a laptop's speakers stay silent while every register reads correct. Only sent if the pin advertises EAPD. |

---

## 6. Stream DMA: BDL and the stream descriptor

The sample buffer is 16 contiguous pages = 64 KiB = 16384 stereo 16-bit frames
≈ 341 ms at 48 kHz. `fill_tone()` writes a square wave into it, integer-only
(every kernel C file compiles `-mno-sse` and cannot use a `double`; a square
wave needs no trigonometry anyway).

The buffer is **cyclic** — the controller loops the BDL forever — so the wave
has to close on itself. `fill_tone()` rounds to a whole number of periods and
derives each sample's phase from that count, which snaps the playable
frequency to a multiple of 48000 / 16384 ≈ 2.93 Hz and reports the result
through `hda_tone_hz()`. Anything else leaves a partial period at the wrap
point, i.e. an audible click 2.9 times a second.

The BDL has **two** entries, each covering half the buffer, both with IOC set.
Two rather than one for two reasons: the spec requires `LVI ≥ 1`, so a
single-entry list is illegal; and two entries halve the time between "DMA is
running" and the first observable completion interrupt.

The output stream descriptor at `0x80 + 0x20 * GCAP.ISS` is then programmed:

```
SDnCTL   = 0                       ; stop
SDnCTL   = SRST                    ; reset, then clear and wait for 0
SDnSTS  <- BCIS|FIFOE|DESE         ; clear whatever the last run latched
SDnCBL   = 65536                   ; whole cyclic buffer, bytes
SDnLVI   = 1                       ; *index* of the last entry, not the count
SDnFMT   = 0x0011                  ; must match SET_CONVERTER_FORMAT
SDnBDPL/U= BDL page                ; physical, split low/high
SDnCTL   = (tag << 20) | IOCE      ; stream tag 1, interrupt on completion
INTCTL  |= GIE | (1 << stream)     ; master enable + this descriptor
SDnCTL  |= RUN                     ; go
```

`SDnLPIB` then reports the controller's own byte position in the buffer as it
reads, which is the cheapest available proof that DMA is really happening
rather than merely configured.

`hda_init()` programs all of this but starts nothing, and `kernel_main` starts
nothing either: a normal boot is silent until a LibOS asks for sound. (A
440 Hz boot test tone used to play from the normal-boot tail; SCRUM-287
removed it. The KUnit suites drive `hda_play_tone()` themselves.)

---

## 7. The completion interrupt

There is no MSI support in this kernel and no I/O APIC, so the controller's
interrupt arrives as a legacy PCI **INTx** on an 8259 line. That line is not a
constant: firmware routes it and records the result in the function's PCI
`Interrupt Line` register (config offset `0x3C`, added to `src/pci.h` for
this). QEMU routes HDA to IRQ 11 in practice; the driver reads it and never
assumes it.

`hda_init()` therefore does its own IDT wiring, rather than `kernel_main`
doing it the way IRQ0/IRQ1 are done:

```c
idt_set_gate(32 + line, (uintptr_t)irq_hda_stub);   /* vector first  */
if (line >= 8) pic_unmask_irq(2);                   /* slave cascade */
pic_unmask_irq(line);                               /* unmask second */
```

The ordering matches `kernel_main`'s IRQ1/`kbd_init()` precedent, and for the
same reason: the other way round, an interrupt arriving in between lands on
`idt_init()`'s `default_stub`, whose bare `iretq` sends no EOI and wedges the
line for the rest of the boot.

`irq_hda_stub` (`src/isr.s`) is a clone of `irq1_stub` calling
`hda_irq_handler()`, which reads `INTSTS`, and if this stream's bit is set:
latches any `FIFOE`/`DESE` for a test to inspect, clears the status bits, and
counts the completion. It always sends EOI, including for an interrupt whose
bit is clear — INTx is shareable, and the PIC set an in-service bit either
way.

`hda_init()` refuses to wire IRQ 0, 1 or 2 (`HDA_ENOIRQ`) and carries on
without completion interrupts instead. There is no shared-IRQ dispatch in this
kernel — one vector, one handler — so a controller routed onto one of those
would have this driver's stub replace the timer's or the keyboard's. A silent
tone is recoverable; a dead timer is not.

The same rule is why the USB host controllers never wire their INTx line,
even though QEMU can route one of them onto this controller's line (it does
with today's device list). They run with `USBINTR = 0` and are polled from
`irq0_handler()`, so this stub stays the only one on the line
(`docs/drivers/usb.md` §3). With today's list, QEMU's default e1000 shares
the line too, but nothing drives it, so it never raises the line.

Timed tones follow `src/speaker.c` exactly: `hda_play_tone()` records a
deadline and returns, and `hda_tick()` — called from `irq0_handler()` right
after `speaker_tick()` — clears `SDnCTL.RUN` once it passes. That is the
property a future `exo_sound_pcm` needs in order not to make a LibOS sleep
through its own audio.

---

## 8. API reference

| Function | Returns | Notes |
|---|---|---|
| `hda_init()` | `HDA_OK` / negative | Full bring-up. Bounded, never halts, soft-fails in `kernel_main`. |
| `hda_present()` | `int` | 1 once a controller is found and mapped. |
| `hda_play_tone(hz, ms)` | `HDA_OK` / `HDA_EINVAL` / `HDA_ENODEV` | Non-blocking. `ms == 0` = until `hda_stop()`. Rejects outside `[20, 20000]` Hz, leaving the stream untouched. |
| `hda_stop()` | — | Clears `SDnCTL.RUN`. |
| `hda_is_playing()` / `hda_tone_hz()` | `int` / `uint32_t` | State, and the frequency actually programmed after snapping. |
| `hda_tick(now_ms)` | — | Called from `irq0_handler()`; ends a timed tone. Wrap-safe. |
| `hda_irq_handler()` | — | Called from `irq_hda_stub`. |
| `hda_codec_verb(codec, node, verb, &resp)` | `HDA_OK` / `HDA_ETIMEDOUT` | One synchronous verb round trip through CORB/RIRB. |
| `hda_reg_read8/16/32(off)` | value | Global registers; 0 when not present. |
| `hda_sd_read32/16(off)`, `hda_sd_status()` | value | This driver's output stream descriptor. |
| `hda_bar_base()`, `hda_codec_addr()`, `hda_dac_node()`, `hda_pin_node()`, `hda_stream_index()`, `hda_irq_line()` | value | Discovered topology. `0` (or `0xFF` for codec/IRQ) means "none". |
| `hda_corb_phys()`, `hda_rirb_phys()`, `hda_bdl_phys()`, `hda_buf_phys()` | `uint64_t` | The DMA pages, for asserting the registers point at them. |
| `hda_stream_position()`, `hda_irq_count()`, `hda_stream_errors()` | `uint32_t` / `uint8_t` | `SDnLPIB`, completion count, latched `FIFOE`/`DESE`. |
| `hda_dump()` | — | One-screen serial summary; called from `kernel_main`. |

Status codes: `HDA_ENODEV`, `HDA_ENOCODEC`, `HDA_ETIMEDOUT`, `HDA_ENOMEM`,
`HDA_EINVAL`, `HDA_ENOIRQ`, `HDA_EMAP`, `HDA_ENOOUT`.

---

## 9. Testing

`tests/kernel/test_hda_k.c`, registered as the `hda` suite in
`tests/kernel/test_runner.c` right after `pci` (which it depends on). Eleven
tests, driving the real driver against real emulated hardware — there is no
way to fake an MMIO register block or a codec's verb responses from inside the
kernel, and a mock would prove nothing about the one thing this ticket is for.

`docker-test`/`docker-ci` pass
`-device intel-hda -device hda-output,audiodev=snd0 -audiodev none,id=snd0`,
so every assertion is unconditional: a build that stops finding the
controller, the codec or a DAC is a regression here, not a machine without a
sound card.

The two that matter most:

- **BDL DMA runs** — `SDnLPIB` changes across a ~400 ms window with interrupts
  enabled. This is what separates "registers hold the right values" from "the
  controller is reading our memory."
- **Completion IRQ fires** — `hda_irq_count()` increases and
  `hda_stream_errors()` stays 0. That is the whole path: IOC on a BDL entry →
  `SDnSTS.BCIS` → INTx → the 8259 line out of PCI config space → vector
  32 + line → `irq_hda_stub` → `hda_irq_handler`.

Both need interrupts, so they `sti` for exactly their own wait and `cli`
afterwards — `kernel_main` does no blanket `sti` before `run_tests()`, and no
suite may leak an IRQ0 window into the next one (see
`test_doomgeneric_timer_k.c`'s header). The suite's cleanup calls
`hda_stop()`, because these are the only tests that leave a DMA engine and an
unmasked IRQ line running while they measure.

**Audibility** is not CI-provable: headless Docker has no audio backend, and
`-audiodev none` runs the entire DMA path and discards the samples. What CI
asserts is the chain up to the point samples leave RAM.

Two ways to go further, both worth knowing:

- **Listen to it.** A normal boot is silent, so run Doom (sfx and music play
  through the mixer, §12). Use `make run` (host QEMU) with a real backend
  in place of `-audiodev none,id=snd0` — `pipewire`, `pa` or `alsa`,
  whichever the host runs; `qemu-system-x86_64 -audiodev help` lists what the
  binary supports. **Avoid `sdl` for anything timing-sensitive:** measured
  with the §12.12 profiler it drains the stream at ~52 kHz (about 8% fast,
  wandering ±0.6% window to window) where `pipewire`, `pa` and `alsa` hold
  48.0 kHz — the music's tempo is the DAC's consumption rate, so SDL makes
  it fast and uneven.
- **Capture it, which is reproducible and needs no speaker.**
  `-audiodev wav,id=snd0,path=out.wav` writes what the codec received to a
  WAV file on exit. That is how the amp-gain bug in §10 was found and fixed:
  the file should hold a ~440 Hz square wave at peak amplitude
  `HDA_TONE_AMPLITUDE` (8192), and before the fix it held the right frequency
  at a peak of 322.

---

## 10. Design decisions and gotchas

- **`OUT_AMP_CAP`'s step *count* is bits 14:8; bits 22:16 are the step
  *size*.** Reading the wrong one gave the most instructive bug of this
  ticket, because it produced a driver that looked perfect: every register
  read back correct, DMA ran, the completion interrupt fired, all eleven tests
  passed — and the tone came out about 28 dB down, plainly visible in a capture
  and completely inaudible on a speaker. QEMU's codec reports a step size of 3
  against 74 steps, so a gain of 3/74 scaled to 10/255 of full output: the
  measured peak was 322 where the driver writes 8192. Nothing inside the
  kernel can measure loudness, so the regression test asserts the codec's own
  gain readback equals its advertised maximum (and explicitly *not* the
  step-size field). The general lesson: for an audio path, "every register is
  correct" and "you can hear it" are genuinely different claims, and only a
  capture settles the second one — `-audiodev wav,id=snd0,path=out.wav` is the
  cheapest way to get one.

- **`SDnSTS` is a byte register at descriptor offset `0x03`, and only an
  access to `0x03` can clear it.** It shares one 32-bit location with
  `SDnCTL`, so a dword read at offset `0x00` conveniently returns the status
  in bits 31:24 — and a dword write carrying a status bit is silently
  dropped, because the control register's writable mask does not cover those
  bits. This is not cosmetic: `SDnSTS.BCIS` is what holds INTx asserted after
  a buffer completion, and INTx is level-triggered, so a clear that does not
  clear means the handler is re-entered the instant it returns, forever. This
  cost a full debugging cycle during SCRUM-210 and is exactly what it looks
  like: every register reads correct, the boot wedges with no fault and no
  output.
- **`RINTCNT` is flow control, not just an interrupt divisor.** The controller
  stops fetching from the CORB once `RINTCNT` unread responses have
  accumulated, and resumes only when software clears `RIRBSTS.RINTFL`. The
  obvious `RINTCNT = 1` therefore makes the command ring work *exactly once*
  unless every caller clears `RIRBSTS` first. The driver does both: `0xFF`, so
  the throttle stays far from a driver that sends one verb at a time, and a
  clear on both sides of every command. QEMU models this faithfully
  (`intel_hda_corb_run()`), so it is not a hardware-only concern.
- **The reset handshakes cannot be strictly asserted.** Both `CORBRP.RST` and
  `SDnCTL.SRST` are specified as "set it, wait to read it back set, clear it,
  wait to read it back clear", but QEMU completes each reset inside the
  register write and never presents the intermediate state. Linux tolerates
  the same thing (`azx_reset_corb_rp()`, `azx_stream_reset()` both use bounded
  loops that simply fall through). The driver waits, ignores that wait's
  result, and checks the *final* value — which is the part that matters.
- **The first output stream descriptor index is `GCAP.ISS`, read at runtime.**
  Input descriptors come first in the register block. Hardcoding 0 programs a
  capture stream, which on QEMU means a stream that never advances.
- **`-device intel-hda` alone is not enough.** It instantiates the controller
  with no codec attached, so `STATESTS` reads 0 and there is no widget tree.
  SCRUM-209 only needed the PCI function to exist; every QEMU invocation in
  the `Makefile` and `docker/Dockerfile.qemu` now also passes
  `-device hda-output,audiodev=snd0 -audiodev none,id=snd0`.
- **DMA memory comes from `alloc_pages_contig_owned()`, not `kmalloc`.** The
  bump allocator is finished once `page_alloc_init()` has run, and a BDL names
  physical addresses, so contiguity is a requirement rather than a
  convenience. The upper halves of the CORB/RIRB/BDL base registers are
  written as 0 deliberately, not by omission: on a 256 MiB machine every page
  is below 4 GiB, and the code that computes them (`phys >> 32`) is correct
  for a machine where they are not.
- **A completion cleared while IF is off makes the slave PIC raise a spurious
  IRQ15 (SCRUM-227).** IRQ11 is level-triggered at the slave but reaches the
  master on edge-triggered IRQ2. When `SDnSTS.BCIS` latches with interrupts
  off and `stream_program()` clears it before `sti`, the master still holds
  the request and the slave doesn't. This is normal 8259 behaviour, not a
  driver bug, so the fix belongs at the PIC: `docs/drivers/pic.md` §9's
  vector-0x2F handler EOIs the master. Before that existed, the spurious IRQ
  hit `default_stub`, IRQ2 stayed in service, and HDA's completion interrupt
  stopped for the rest of the boot. The failure: DMA advancing, the PIT
  ticking, and the refill count frozen at 0, roughly one test boot in ten.
  If refills stall again, `test_hda_pcm_k.c`'s refill assertions now print a
  dump on failure (controller, PCI INTx status per function, PIC
  IRR/ISR/IMR/ELCR, and handler entries vs. counted completions). An `isr`
  with bit 2 set is this bug.
- **No FPU or XMM state is involved.** This driver is integer-only and names
  no XMM register, so the "nothing saves FPU/XMM on kernel entry" invariant
  (`docs/syscall_spec.md` §3.4a) is untouched — including inside
  `hda_irq_handler`, which runs from a real hardware interrupt.
- **No MSI, no capability-list walk.** `docs/drivers/pci.md` §8's note about
  the capability list at offset `0x34` still stands: nothing walks it. INTx is
  what this ticket wires, and it is sufficient because the PIC and IDT already
  exist.
- **No ownership or binding layer.** Ring 0 only, like `src/ata.c` before
  SCRUM-188. `exo_sound_pcm` and an HDA binding table are separate tickets.

---

## 11. Where the samples come from

This driver plays whatever is in its cyclic buffer. `kernel_main` puts a
synthesized 440 Hz tone there at boot (SCRUM-210); Doom's real sound effects
are decoded by a separate module, `src/doom_dmx.c/h` (SCRUM-211). The two are
joined by `src/pcm_mixer.c/h` and the streaming mode described in §12
(SCRUM-212), and reached from ring 3 through `exo_sound_pcm` (§12.5,
SCRUM-213) — which is now the only thing on a normal boot that starts a
stream.

The gap that mixer has to close, which is the reason it exists at all:

| | DMX lump (`doom_dmx_t`) | HDA stream |
|---|---|---|
| Sample format | 8-bit **unsigned** | 16-bit signed |
| Channels | mono | 2 (`HDA_BYTES_PER_FRAME` = 4) |
| Sample rate | **five different rates**, see below | `HDA_SAMPLE_RATE_HZ` = 48000, fixed |

`doom_dmx_to_s16()` closes the first row and nothing else — and the mixer does
not call it, because it needs the conversion fused with the gain and the
interpolation rather than as a separate pass over a copy. The second row is a
duplication. The third is the one that needed actual work, and it is worse
than the folklore suggests: DMX lumps are commonly described as "always
11025 Hz", and freedoom2 v0.13.0's 109 `DS*` lumps are 67 at 22050 Hz, 38 at
11025, 2 at 17990, 1 at 16000 and 1 at 44100. `tests/kernel/test_doom_dmx_k.c`
asserts that histogram exactly, so a mixer written against a single assumed
input rate will be caught by that test's neighbours rather than by two thirds
of Doom's effects quietly playing an octave low.

`doom_dmx_t.samples` points into the identity-mapped IWAD module and is
read-only for the life of the mount, so the mixer reads through it directly
rather than copying — see `src/doom_dmx.h` for the rest of the contract,
including the 16 padding samples stripped at each end. The corollary is a
lifetime rule: **a voice must not outlive its mount**, so anything calling
`doom_wad_unmount()` calls `pcm_mixer_reset()` first.

### 11.1 The decoder (`src/doom_dmx.c/h`, SCRUM-211)

A `DS*` DMX lump is an 8-byte header (format tag, rate, sample count) followed
by 8-bit *unsigned* mono PCM. Three properties of the decoder are
load-bearing:

- **It is zero-copy, deliberately.** `doom_dmx_t.samples` points into the
  mounted IWAD — the same "there is nowhere to copy 28 MiB to" reasoning
  `src/doom_wad.h` gives for the mount itself. Nothing is allocated and nothing
  freed; `doom_dmx_to_s16()` is the one call that writes, and only into a buffer
  the caller supplies.
- **The 16 padding samples at each end are dropped**, which is why
  `num_samples` is the header count minus 32. They are not silence (DSPISTOL's
  raw body starts 145, 144, 141; its first audible sample is 156), so keeping
  them clicks at both ends of every effect.
- **The rate is reported, never assumed** — see the histogram above. HDA output
  is pinned at 48 kHz, so resampling is the mixer's job, per voice.

The sfx lookup is **name-based** (`doom_dmx_find_sfx(wad, "pistol", …)`), not
`sfxenum_t`-based, because the enum → name mapping lives only in
`src/doom/sounds.c`'s `S_sfx[]` and `doom_dmx.c` is globbed into *shipped*
kernels, where nothing from `src/doom/` links. To still prove the enum leg,
`build.sh` compiles `src/doom/sounds.c` under `TESTING` — the second instance
of the narrow exception `src/doom/tables.c` already is (see
`docs/syscall_spec.md` §2.4, which lists all four vendored files the kernel
image links). Rewiring Doom's sound module onto the decoder is §12.6, not
this section.

---

## 12. Streaming mode: the software mixer

`src/pcm_mixer.c/h` (SCRUM-212) holds up to `PCM_MIXER_VOICES` = 8 voices —
matching `src/doom/s_sound.c`'s `snd_channels` — each reading a decoded DMX
lump at its own rate, summed and clipped into the interleaved stereo frames
this driver DMAs. It is the *second* of two mutually exclusive modes on the
same stream descriptor and the same 64 KiB buffer; `hda_play_tone()` is the
first.

**It is two files for a reason.** `src/pcm_mixer.c` includes no device header;
the streaming loop that feeds the controller (`hda_pcm_*`) lives in
`src/hda.c`. That is the same split `src/doom_sfx_tone.c` has from
`src/speaker.c`, and it is what lets `tests/kernel/test_pcm_mixer_k.c` assert
the *exact samples* with no controller present. A mixer written inside the IRQ
handler could only ever be checked by "`SDnLPIB` moved and nothing crashed" —
precisely the assertion that misses a phase step computed the wrong way round.
The cost is that `PCM_MIXER_RATE_HZ`/`_CHANNELS` restate
`HDA_SAMPLE_RATE_HZ`/`HDA_CHANNELS`; `test_hda_pcm_k.c` sees both headers and
asserts they agree.

Each voice reads its lump in place, resampled by its own 16.16 phase
accumulator with linear interpolation; voices are summed in `int32_t` and
**saturated**, not wrapped, to `int16_t`. `pcm_mixer_render()` writes *every*
frame it is given — silence for an empty mixer — which is also what stops a
finished effect looping in the cyclic buffer.

### 12.1 Why the BDL is diced differently

A tone is written once and loops forever, so `HDA_BDL_ENTRIES` = 2 is plenty.
For a stream that is rewritten continuously, **the entry size is the latency**:
nothing started can be heard until the DMA engine reaches an entry written
after the request. At two entries that is 8192 frames, ~171 ms — a gunshot a
sixth of a second after the trigger, an order of magnitude worse than Doom's
frame period.

So streaming programs `HDA_BDL_ENTRIES_PCM` = 16 entries over the *same*
buffer: `HDA_PCM_ENTRY_FRAMES` = 1024 frames, ~21 ms each, ~47 completion
interrupts a second. Nothing about the buffer or its physical pages changes —
only how finely it is diced, and therefore how often the handler refills a
slice. `bdl_program(entries)` rewrites the list in place and records the count;
`stream_program()` derives `LVI` from that count. **Each mode programs its own
layout on entry**, so neither has to undo the other's on exit, and a tone
started after a stream (or the reverse) is correct without a caller sequencing
them.

### 12.2 The refill, and why it trails the read head

`pcm_refill()` runs inside `hda_irq_handler()`, after the `SDnSTS` clear —
deliberately after, because that write is what deasserts the level-triggered
INTx line and the mixing is by far the longest thing the handler does.

It reads `SDnLPIB` to find the entry the controller is inside now, and renders
every entry from its own cursor up to (not including) that one. Those entries
have been consumed, so overwriting them puts the fill almost a full buffer
ahead of the read head — which is what makes a 21 ms slice safe rather than
marginal. Catching up in a **loop**, rather than assuming exactly one entry per
interrupt, is what makes a coalesced or missed completion cost one longer
render instead of a permanent hole in the output; the loop is bounded by the
entry count.

Because the handler runs with IF clear, `pcm_mixer_render()` sees a stable
voice table without a lock of its own. The mixer's *mutators* — called from
ordinary kernel context — do their own `cli`/`sti` pair for the few
instructions in which a voice is half-written, the same primitive and the same
reason as this file's `irq_save()`/`irq_restore()`.

### 12.3 The stream never stops

`hda_pcm_start()` leaves the stream running with no voices sounding, emitting
the silence `pcm_mixer_render()` writes for an empty mixer. Stopping per effect
would reset `SDnLPIB` and reintroduce exactly the start-up latency the 16-entry
split exists to remove, and a restart mid-DMA is audible as a click. Idle cost
is one interrupt every ~21 ms writing zeros.

That `pcm_mixer_render()` writes *every* frame it is given — silence included,
rather than leaving frames it does not reach — is what guarantees no leftover
of a previous tone or a finished effect can loop in the cyclic buffer.

### 12.4 The real-time budget, and how it is asserted

The refill mixes up to 8 voices over 1024 frames, ~47 times a second, with
interrupts off. That is a budget, and the honest way to check it is not to
assert in a comment that integer multiply-adds are cheap:

- `hda_pcm_underruns()` counts `FIFOE` — the controller reaching a slice the
  mixer had not finished writing. Under streaming that is the *only* failure a
  too-slow render can produce, so `tests/kernel/test_hda_pcm_k.c` requires it
  to stay 0 with every voice sounding.
- The "frame timing is unaffected" half of SCRUM-212's acceptance is checked as
  a **ratio between two independent clocks**, because measuring one against
  itself proves nothing: a test that timed its own wait with
  `kernel_get_ticks_ms()` would spin longer in wall time and still report the
  interval it asked for. Instead the PIT's millisecond count gates the wait and
  the stream's own DMA rate is the reference — refills are driven by the
  controller finishing frames at 48 kHz, which owes nothing to IRQ0, so a
  handler holding interrupts off long enough to lose timer ticks would inflate
  the refill count over a fixed number of PIT milliseconds.

### 12.5 Reaching it from ring 3 (SCRUM-213)

`exo_sound_pcm` (#28) and `exo_sound_pcm_stop` (#29), in
`src/syscall_sound.c`, are the LibOS-facing end of everything above. A caller
hands over 8-bit unsigned mono samples and the rate they were recorded at, and
gets back a voice handle. `exo_sound_pcm_params` (#30, SCRUM-214) re-places a
voice already sounding, over `pcm_mixer_set_params()` — recomputing that voice's
gains through the same panning law `pcm_mixer_start()` uses and touching nothing
else, so a live sound can follow the player as they turn without being
restarted or re-admitted.

Three things are worth knowing here rather than only in
`docs/syscall_spec.md` §3.5b, because they are properties of *this* driver:

- **There is no acquire, and no binding table.** The eight voices already are
  the admission policy, so an exclusive owner would answer a question the
  mixer answers better. Ownership is recorded per voice instead.
- **The samples are copied into kernel pages.** `pcm_mixer_render()` runs
  inside `hda_irq_handler()`, under whatever CR3 is loaded when the completion
  interrupt lands, and the caller may unmap or free its buffer as soon as the
  syscall returns — so a voice cannot hold a ring-3 pointer. The copy is what
  makes the voice's lifetime the kernel's.
- **The stream is started lazily**, by the first successful #27, not by
  `syscall_sound_init()`. §12.3's idle stream costs ~47 interrupts a second
  forever, and on most boots nothing ever asks for a sound.

### 12.6 What Doom plays through it (SCRUM-214)

`DG_sound_module` now reaches this driver for real: `src/doom_sound_pcm.c`
decodes the effect's `DS*` lump out of the mounted WAD and queues it on #28,
with SCRUM-101's speaker sequencer kept as a per-effect runtime fallback (no
WAD, no such lump, or no controller at all — `docs/syscall_spec.md` §6 Option
C has the selection rule). The acceptance test asserts the shotgun's own first
sample on the voice and then watches `SDnLPIB` move, so what is checked is this
driver playing that lump rather than a voice having been started.

Still open on this line: revocation (`src/revoke.c`) has no sound leg — an
exiting LibOS loses its voices via `syscall_sound_release()`, a revoked one does
not — and Doom's music is still silent, since `DG_music_module` is MUS/MIDI
rather than PCM. Both ends of the music path now exist, the mixer's voice
(§12.7) and a synth rendering into its format (§12.8–§12.10); the stream syscalls join them
(SCRUM-219, `docs/syscall_spec.md` §3.5c) and SCRUM-220 wires Doom to them.

### 12.7 The music voice (SCRUM-218)

Everything above mixes 8-bit mono DMX lumps of known, finite length, read in
place from the IWAD. Music is none of those: 16-bit stereo, already at 48 kHz,
continuous for minutes, and produced a chunk at a time by a synthesiser in
ring 3. So `src/pcm_mixer.c` has a second *kind* of voice rather than a ninth
entry in its table:

- **One voice, outside the sfx table.** It takes no slot and has no priority,
  so `pcm_mixer_start()`'s stealing cannot reach it and `pcm_mixer_stop_all()`
  does not touch it. A sound effect must never be able to silence the
  soundtrack.
- **A ring of interleaved stereo frames**, filled by `pcm_mixer_music_write()`
  and drained one frame per output frame by `pcm_mixer_render()` — summed into
  the same accumulators as the sfx voices, so the existing saturating clip is
  still applied exactly once, to the total. No resampling: the synthesiser
  resamples on its side, where the cost is visible to the application
  spending it.
- **Its own level**, `pcm_mixer_music_set_volume()`, 0..127 with 127 a
  bit-exact pass-through. It belongs to the voice rather than to the ring, so
  it survives a song change — Doom sets it before the first song exists.

**The mixer does not own the ring.** `pcm_mixer_music_open()` is handed the
storage, which keeps `pcm_mixer.c` allocation-free and leaves the pages with
whoever can account for them (the stream syscalls, SCRUM-219). Close the voice
before freeing its ring.

**Size.** 48 kHz × 2 channels × 2 bytes is 192 KB/s, so every 100 ms of buffer
is ~19 KB of kernel memory held while a song plays. `PCM_MIXER_MUSIC_PAGES` =
12 gives 12288 frames, **256 ms**: enough for a refill to arrive eight Doom
tics late before the ring runs dry. Smaller and any hitch in the game loop is
audible; larger and the soundtrack trails the game by the fill level, and a
pause or song change is late by however much was queued. It is a starting
point with a way to judge it — see the underrun counter below — not a derived
constant. Nothing in the mixer requires that size; the tests exercise the wrap
with a 16-frame ring.

**Underrun is silence, not a stall.** `pcm_mixer_render()` runs here, inside
`hda_irq_handler()` with interrupts off, so an empty ring cannot be waited
on — the producer cannot run until the handler returns. A frame with no music
renders the music voice as zero, the sfx voices are unaffected, and
`pcm_mixer_music_underruns()` counts it. Only a voice that is actually
*playing* is counted: one that has been opened but never written to, or
stopped with `pcm_mixer_music_flush()`, is idle on purpose, and counting that
would make the number measure how long nothing was playing rather than how
often something was late.

**A write never blocks and never overwrites.** `pcm_mixer_music_write()`
returns how many frames it took, which may be fewer than offered. The copy
itself runs with the lock dropped: the only thing that can interleave with a
producer is the render interrupt, which only consumes from the front of the
ring, so the free region past the write position is the producer's alone
until it publishes the new count in a single guarded store.

**The write position is derived, `(rd + count) mod cap`, not stored.** A ring
that is off by one at the wrap is a tick once per lap forever, and one less
field is one less thing for the wrap to keep consistent.
`test_pcm_mixer_music_k.c` feeds a *counter* rather than a tone, so a lost,
repeated or stale frame is a wrong number rather than something to hear.

**Latency, end to end.** The fill level of this ring is one delay; the refill
policy of §12.2 is another, and a larger one: an entry is re-rendered just
after the DMA engine has finished with it, so what is rendered now is heard
nearly a whole 341 ms buffer later. For a continuous soundtrack that lag is
inaudible except at the edges — `pcm_mixer_music_flush()` makes a stop
immediate *at the mixer*, but frames already rendered into the HDA buffer
still play out.

`tests/kernel/test_pcm_mixer_music_k.c` is the suite. Its music is not a tone
but a counter — every frame carries its own index, differently per channel —
so a repeated, skipped, swapped or stale frame is a wrong number at a known
position rather than something that would have to be heard.

### 12.8 Where the music comes from: the song reader (SCRUM-215)

§12.7 is the mixer end of the music path. The other end is
`src/libos_doom/doom_midi.c/h`:
the counterpart of `doom_dmx.c` (§11.1) that turns a `D_*` lump into a timed
stream of MIDI events. It decides what note happens when and nothing about how
it sounds; the GENMIDI decoder (SCRUM-216) and OPL3 synth (SCRUM-217) sit
behind it. It runs in ring 3 and is built into the `libos_doom` link; a
`TESTING` kernel also compiles it explicitly so the `doom_midi` suite can run
it from ring 0. A shipped kernel does not carry it.

- **Two input formats, sniffed.** Commercial IWADs store DMX MUS; the pinned
  freedoom2 v0.13.0 stores raw SMF (all 35 `D_*` lumps, 1,258,992 bytes, begin
  `MThd`). `doom_midi_open()` reads the first four bytes: `MThd` is parsed in
  place, `MUS\x1a` is converted first.
- **Why it lives in `src/libos_doom/`.** MUS goes through the vendored
  `src/doom/mus2mid.c`, which allocates through Doom's zone allocator, and
  nothing under `src/doom/` links into a shipped kernel. A subdirectory is out
  of reach of the kernel's `src/` glob, so the reader can call `mus2mid()`
  directly instead of through an installable hook. Under `TESTING` the reader,
  the converter and `memio.c` are compiled into the kernel image
  (`build.sh` step 3b3) with `tests/kernel/z_zone_shim.c` backing
  `Z_Malloc`/`Z_Free` by `kmalloc`/`kfree`. The shim halts on an exhausted
  heap rather than return NULL, matching the real allocator's contract
  (`I_Error`, never NULL), which `memio.c` depends on.
- **`mus2mid` output relies on the default tempo.** It writes division 70 and
  no tempo meta, so the SMF spec's 120 BPM default is what makes a MUS tick
  exactly 1/140 s. It also emits an all-notes-off controller (`B0 7B 00`) the
  first time each channel is used, so a converted song has events the MUS
  lump does not.
- **Every track is validated end to end at open**, on a scratch copy, so a
  song that opens can be advanced without meeting a malformed byte. The bytes
  are inside the read-only mapped IWAD and a runaway parse walks into the next
  lump; every read goes through a cursor that stops at the track's end, a
  varlen is capped at four bytes, and a chunk length is checked against what
  remains. A missing end-of-track is `ETRUNC`.
- **Time is exact integers.** Ticks convert to microseconds with the tempo in
  force at that point, carrying the remainder in 1/division µs so a division
  that does not divide the tempo (7, say) does not drift; no floating point.
  Format-1 tracks merge lazily — the unfinished track with the earliest next
  tick wins, ties to the lower index, which keeps a conductor track ahead of
  the notes it shares a tick with.
- **Looping restarts at the longest track's end-of-track** and resets the tempo
  to the default. Event times stay on one song clock that does not reset at a
  loop, so they never run backwards, even when one `doom_midi_advance()` call
  spans a wrap. Since every pass is identical, any pass the clock has wholly
  overtaken (a long stall, or a loop shorter than the call's interval) is
  skipped arithmetically rather than replayed: no burst of stale notes, and no
  call whose cost scales with interval / loop length. A song of zero length
  finishes instead of looping, as it has nothing to repeat.
- **`mus2mid` is patched to reset its file-scope state** (`queuedtime`,
  `channelvelocities`) on entry. Upstream converts once per song change and
  relies on the initialisers, so a failed conversion's queued delay and every
  song's last channel volumes would otherwise leak into the next song.
- **Not supported, rejected as `EFORMAT`:** SMF format 2, SMPTE division, a
  format-0 header declaring other than one track, and a zero tempo.
- **Running status survives a meta event, not a sysex.** The spec says both
  cancel it, but files that carry on with running status after a track name or
  marker are common and players accept them, so rejecting the song would only
  silence a PWAD. More than `DOOM_MIDI_MAX_TRACKS` (32) tracks is `ETOOMANY`.

`tests/kernel/test_doom_midi_k.c` is the suite: synthetic songs for exact
times and for every rejection (including that every proper prefix of a valid
song is refused), a hand-written MIDI twin for a MUS lump, and all 35 real
lumps opened and played to the end with the count asserted.

### 12.9 What the notes sound like: the GENMIDI instrument table (SCRUM-216)

A §12.8 event says "program 48, note 60"; the OPL3 synth (SCRUM-217) needs to
know what program 48 *is*. Doom answers that from the IWAD's `GENMIDI` lump,
decoded by `src/libos_doom/doom_genmidi.c/h`. The header carries the full byte
map, including which OPL register each operator byte is written to.

- **Layout.** 8-byte `#OPL_II#` magic, 175 × 36-byte records (128 GM programs,
  then 47 percussion instruments for GM notes 35..81), then 175 × 32-byte names:
  11,908 bytes, exactly freedoom2 v0.13.0's lump. A record is a flags word
  (`0x1` fixed pitch, `0x4` two-voice; `0x2` is unused by Doom), a fine-tune
  byte for the second voice's detune, a fixed-note byte, and two 16-byte voices,
  each a modulator and carrier operator, a feedback/connection byte and a signed
  base-note offset.
- **Same contract as the DMX decoder (§11.1).** The table stays in the mounted
  IWAD and must not outlive the mount; a failure leaves `*out` untouched; result
  codes are distinct. Records are returned *decoded by value*, not overlaid,
  because a lump's offset is arbitrary and the `int16` offset need not be
  aligned.
- **The length check is exact.** The lump has no count field, so anything but
  11,908 bytes is `EINVAL`, checked before the magic so a short lump is never
  read. chocolate-doom accepts a larger lump and ignores the tail; a PWAD that
  ships one would be refused here.
- **No `GENMIDI` is `ENOENT`, not an error.** A PWAD-only mount has no
  instruments; what to do about that is the synth's decision.
- **Ring 3 only**, for the reason the reader is: its only consumer is the synth
  in `libos_doom`. A `TESTING` kernel compiles it in `build.sh` step 3b3; a
  shipped kernel carries none of it.
- **What freedoom's table holds**, asserted by the suite: flags `0x4` × 94,
  `0x0` × 32, `0x1` × 25, `0x5` × 24; 46 of the 47 percussion records are fixed
  pitch. The 47th, record 162 (note 69), is a "Null Instrument" with both voices
  at the silent filler (output level `0x3f`, no envelope), so a synth must
  tolerate an instrument that sounds nothing. Single-voice records fill
  voice 1 with the same filler.

`tests/kernel/test_doom_genmidi_k.c` is the suite: a synthetic lump at an odd
address for byte-exact decoding and every rejection (bad magic at each byte,
six wrong sizes, NULLs, out-of-range lookups, a 32-character name, a hand-built
PWAD with no `GENMIDI`), then the real lump with five records asserted field by
field.

### 12.10 What the notes sound like, audibly: the OPL3 synth (SCRUM-217)

§12.8 says *when*, §12.9 says *with what*. `src/libos_doom/doom_opl.c/h`
plays those events on an emulated YMF262 and renders 48 kHz stereo, ready for
the §12.7 music voice. Like its two producers it is ring-3 code: built into
`libos_doom`, and compiled into a `TESTING` kernel (`build.sh` step 3b3) so the
`doom_opl` suite can drive it from ring 0.

- **The emulator is vendored Nuked-OPL3** (`src/nuked_opl3/`, LGPL-2.1+,
  unmodified, pinned in its `README.md`). It is what chocolate-doom uses, and
  it was chosen because it is integer-only. The test kernel compiles it with
  `-mno-sse`, so DOSBox's `double`-based OPL would not build there. The driver
  calls only `OPL3_Reset`, `OPL3_WriteReg` and `OPL3_Generate` at the native
  49716 Hz.
- **The driver is DMX's behaviour, from chocolate-doom's `i_oplmusic.c`.** That
  includes its frequency curve, which sits an octave high and is why GENMIDI
  records carry `base_note_offset = -12`. It also includes its volume curve,
  the MSB-only pitch bend at 32 steps a semitone, the fine-tune detune of a
  two-voice record's second half, channel 9 as percussion (GM notes 35..81, the
  rest dropped), and its reversed OPL3 stereo pan. It departs from DMX in two
  places. Channel volume (CC7), expression (CC11) and the master volume
  *multiply*, where DMX clamps channel volume to the master and has no
  expression at all. And a key already sounding on its channel is retriggered,
  not doubled.
- **Voice allocation: 18 OPL3 channels, one per note**, two for a
  `FLAG_2VOICE` record. When all 18 are busy, a note-on steals the oldest
  *second* voice if any is sounding, those being the non-essential half,
  otherwise the oldest note. A second voice never steals, it is skipped. A
  stolen note's later note-off finds nothing to release, so it cannot key off
  its successor.
- **Resampling is an exact rational step**, not 16.16. Each output frame adds
  49716 to an accumulator in units of 1/48000 of a native sample, so 48,000
  frames consume exactly 49,716 native samples. A truncated 16.16 step (67875)
  would run 0.006% flat and drift three samples a second. Interpolation between
  adjacent native samples is linear, with a 16-bit weight taken by multiply.
  The mixer does no resampling of its own for this voice (§12.7).
- **Silence is exact zero.** A fully attenuated operator does not output 0.
  The chip's sine is one's complement, so it reads −1 on the negative half of
  its phase. A released channel's phase keeps running, which leaves a 1–2 LSB
  square wave, and Nuked reproduces that faithfully. Freezing the phase would
  park it at 0 or −1 at random, which is a DC offset. So whenever no operator
  is keyed and every envelope is at full attenuation, the renderer writes true
  zeros. A master volume of 0 is also rendered as zeros, while the chip keeps
  running, so turning the volume up again resumes mid-note.
- **No GENMIDI means no music.** On a PWAD-only mount `doom_genmidi_find()`
  returns `ENOENT` (§12.9). The caller then has no table to give
  `doom_opl_init()` and keeps music off.
- **Memory.** `doom_opl_t` is caller-allocated and allocation-free, like the
  mixer. It is ~20 KB, mostly Nuked's unused 1024-entry write buffer, so it
  belongs in static storage or a heap, never on the 16 KiB kernel stack.

**What it costs: the epic's risk, measured.** The suite plays one second of
`D_OPENIN` the way Doom will: per 35 Hz tic, advance the song, apply the
events, render that tic's frames. Under the CI configuration (QEMU TCG, no
KVM, `-O2 -mno-sse` kernel build) that is **169 ms per second of music: 4.8 ms
of every 28.57 ms tic, ~17%**. That covers 336 events with a peak of 16
voices. The same loop natively on a desktop host is ~21 ms (~2%). It fits the
budget without amortising across frames. The number is printed, not asserted,
because a timing assertion would fail on a slow CI host rather than on a slow
synth. One lever is unused if it is ever needed: Nuked emulates all 36
operators every sample whether or not they are sounding.

`tests/kernel/test_doom_opl_k.c` is the suite. A synthetic GENMIDI holds a pure
sine with instant attack and release. Against it the suite asserts 440 rising
zero crossings a second for A4, exact silence after a release, 49,716 native
samples per 48,000 frames, 18-then-steal-the-oldest, the two-voice and
percussion rules, and the volume controllers. A real freedoom2 piano note is
asserted against a recorded FNV-1a checksum (`0xe9c13c5b`): a regression
guard, not a proof. The suite then prints the render cost above.

The stream syscalls (SCRUM-219, #32–#34) now carry rendered frames into ring 0
and own the ring's pages.

### 12.11 Doom plays it: the music module (SCRUM-220)

`DG_music_module` (`src/doom_sound.c`) is now eleven one-line calls into
`src/libos_doom/doom_sound_music.c/h`, which is where the logic lives so a
ring-0 suite can drive it — the same split SCRUM-214 made for effects, and for
the same reason it sits in `src/libos_doom/` beside its producers (the kernel
glob must not see `doom_opl`). `Poll` is no longer `NULL`: `i_sound.c` calls it
from `I_UpdateSound`, once per rendered frame via `S_UpdateSounds`.

- **`RegisterSong`** opens the lump with `doom_midi_open` (MUS or MIDI is
  sniffed there) into one static song slot — Doom holds one song at a time — and
  returns NULL for anything unparseable, which costs that level its music and
  nothing else. **`PlaySong`** finds `GENMIDI` once in the mounted WAD, resets
  the synth, rewinds and sets looping. **`StopSong`** keys everything off and
  releases the stream (`exo_sound_stream_stop`), so a level change starts clean.
- **Pacing is the ring, not the frame rate.** A poll renders only what the
  stream has room for, up to a fill target of `DOOM_MUSIC_TARGET_FRAMES` (8192,
  170 ms of the 256 ms ring) and at most `DOOM_MUSIC_MAX_POLL_FRAMES` (4096,
  85 ms) per call, so a stalled frame is caught up over the next few rather
  than in one hitch, and a poll that finds the ring full does no work at all.
  **The song clock is frames rendered**, so the music cannot drift against
  the DAC; the wall clock is never the song's time. Events are applied
  **sample-accurately**: `render_step` fetches the events due by the end of the
  step (rounded up to a whole ms for `doom_midi_advance`), then splits the
  render at each event's own output frame (`ceil(time_us * 48000 / 1e6)`) and
  applies it there. Events fetched past the step's end stay queued for the step
  they belong to, and the release tail starts only once that queue is empty.
  (Applying every due event at the start of a 256-frame step, from a
  whole-ms clock, put notes 0–6 ms late by a different amount each time — an
  audibly uneven pulse that looked like a pacing bug.) Ring 3 cannot ask how much room there is — the only answer is a write's
  result (`space` in the high word, `docs/syscall_spec.md` §3.5c) — so it
  estimates the drain since its last write from wall time and lets each write's
  answer correct it. An estimate that is too high costs a short write, whose
  unaccepted frames are kept and sent first on the next poll; one that is too
  low costs nothing.
- **Pause drops the queue as well as the notes, and takes the song back with
  it.** Notes-off alone would leave up to 170 ms of the chord in the ring, so
  `PauseMusic` also releases the stream. Those frames were rendered but never
  heard, so the song is put back to where the *listener* had got to: the synth
  is reset and the events up to that point replayed into it (programs, volumes
  and the notes that should be sounding, no samples rendered), rather than
  resuming from the render position and losing whatever fell in the dropped
  window. Held notes re-attack on resume. `ResumeMusic` then restarts at that
  position, with no catch-up burst. Pausing in the release tail of a finished
  song just ends it.
- **Volume is passed through, not scaled.** The ticket expected Doom's 0..15
  slider; `S_SetMusicVolume` in fact takes 0..127 (`m_menu.c` multiplies the
  slider by 8), which is exactly the stream's range, so `SetMusicVolume` calls
  `exo_sound_stream_volume` directly and the synth's own master stays at 127
  rather than attenuating twice.
- **Degradation is a runtime rule, as for effects** (`docs/syscall_spec.md`
  §6 Option C): no WAD, no `GENMIDI`, or a bad lump silences that song only;
  *any* error from the stream — `-EXO_ENODEV` on a machine with no HDA
  controller above all — latches music off for the run, so the game never pays
  a failed syscall per frame.
- **Budget.** `libos_doom` is now 106 code pages and 112 data+bss pages against
  the 192/192 caps (`LIBOS_LAUNCH_MAX_*_PAGES`), so no raise was needed. Cost of
  a poll is the synth's cost per second of audio it renders — SCRUM-217's
  169 ms per second under QEMU TCG, 4.8 ms per 35 Hz tic — because a poll
  renders exactly the audio that has drained since the last one.

`tests/kernel/test_doom_sound_music_k.c` drives
`Register→Play→Poll×N→Stop` from ring 0 against the real mixer and the mounted
freedoom2 `D_OPENIN`/`GENMIDI` lumps, with a hand-advanced clock and the test
itself as the DAC (`pcm_mixer_render`). It asserts the pacing claims by
counting: a full ring does zero work, draining *n* frames makes the next poll
render exactly *n*, and frames rendered equals frames consumed plus frames
queued. Pause, loop/ending, volume, and bad input are covered; the
`-EXO_ENODEV` latch is not reachable while the suite requires the controller.

### 12.12 Audio timing profile (`AUDIO_PROFILE=1`)

Two serial reports, compiled in only with `make docker-build AUDIO_PROFILE=1`
(`docker-run-kernel`, `docker-test` and `run` take it the same way; `build.sh`
adds `-DAUDIO_PROFILE` to `CFLAGS`, which reaches the kernel and the ring-3
`libos_doom` target). Off by default: the strings are absent from the default
binaries and nothing in the hot path changes. With it on, each report prints
every 10 s of play and the music one also at `StopSong`; grep `MUSPROF` /
`HDAPROF`.

**`MUSPROF`** (ring 3, `src/libos_doom/doom_sound_music.c`; reset by
`PlaySong`) measures the producer:

```
MUSPROF poll: n dt min/avg/max ms  hist(<=20,40,80,170,>)  cost max/avg ms
MUSPROF ring: fill min/avg/max frames  starved  underruns
MUSPROF notes: n late min/avg/max us  hist(<1,2,4,>=4ms)
```

- `dt` is wall time between polls. The ring is topped up to 170 ms, so a gap
  past that starves it (`starved` = polls that found it empty; an estimate in
  ring 3, exact in ring 0). `underruns` is the mixer's own count, ring 0 only.
- `late` is how long after its song time a note-on is applied. With sample-
  accurate delivery (§12.11) it is the sub-sample rounding, under 21 µs; it was
  0–6 ms before. It cannot see anything downstream of the stream write.
- `cost` is one poll's wall time at 1 ms resolution.

**`HDAPROF`** (kernel, `src/hda.c`) measures the consumer, which `MUSPROF`
cannot:

```
HDAPROF irq: n dt min/avg/max us  sd us  catchup max  multi  fifoe
HDAPROF rate: Hz over ms (nominal 48000)  tsc=cyc/ms
HDAPROF clocks: since first report pit=ms  rtc=s (+-1)
```

- `dt` is the TSC interval between refill interrupts (nominal 21,333 µs),
  converted with the window's own cycles-per-ms; `catchup`/`multi` count
  interrupts that refilled more than one entry.
- **`rate` is the number that matters for tempo.** The song clock counts frames
  rendered, so the tempo the listener hears is exactly the rate the controller
  consumes the stream: refills × `HDA_PCM_ENTRY_FRAMES` per PIT second. Its
  resolution is one entry per window (±100 Hz over 10 s), so 47.9–48.2 kHz is
  nominal.
- `clocks` cross-checks the PIT against the CMOS RTC (host-driven), to tell a
  fast DAC from a PIT that lost ticks under KVM. They agreed to the second over
  70 s.
- It is **printed from the stream-write syscall, never from the IRQ** (a
  serial write there would itself delay the next refill). The syscall runs with
  IF clear, so each report (a few short lines per 10 s) can delay one refill
  slightly; the 16-entry ring has ~340 ms of headroom.

**What it found** (the reason this exists): the music was "90% right but
jittery" with every producer-side number clean. `MUSPROF` showed note delivery
snapped to a 5.3 ms grid (fixed by §12.11's sample-accurate delivery);
`HDAPROF` then showed QEMU's `sdl` audio backend draining at ~52 kHz, ±0.6%,
with 8–29 ms refill-interrupt spread, against 48.0 kHz and a tight interrupt
interval on `pipewire`, `pa` and `alsa`. That one is the host's, not the
guest's — nothing in the guest can see or fix it, only the backend choice.

## Real hardware

First run on a Lenovo Yoga 7 14IAL7 (Alder Lake), and what a laptop does that QEMU's
`hda-output` does not:

- **Class 0401, not 0403.** Intel controllers report the audio DSP's class when firmware
  enables it, which it does on machines with digital microphones. The HDA registers are
  still at BAR0 and the codec link works without the DSP, so `hda_is_controller()` takes
  0401 from Intel only. Missing this looks like a working machine: `-EXO_ENODEV` latches
  Doom onto the PC speaker tones, which a laptop plays loud through its codec, with no
  music and no volume control.
- **The first pin is not the speaker.** The driver ranks pins by Configuration Default and
  walks connection lists back to a DAC, selecting and unmuting along the way.
- **A laptop's speakers are more than one pin.** Every built-in speaker pin is driven, on
  the first one's DAC where the wiring allows (one amp then sets the volume of all), or on a
  second DAC listening to the same stream tag.
- **Some boards misreport a pin.** The Yoga 7 14IAL7 (and Yoga 9 14IAP7) put the bass
  speakers on ALC287 pin 0x17 with a Configuration Default of "no connection", and their
  amps behind Realtek coefficient writes on node 0x20. Driving only pin 0x14 sounds thin:
  the first USB build did exactly that. `g_quirks[]` in `src/hda.c` matches codec id plus
  subsystem id (verb F20, PCI 0x2C as the fallback), corrects the pin, keeps it on DAC 0x02
  (DAC 0x06 has no volume amp) and sends the amp sequence. These are the same facts as
  Linux's `ALC287_FIXUP_YOGA9_14IAP7_BASS_SPK_PIN`. Other vendor amps and GPIO quirks are
  not handled, so a board that needs one stays silent or thin until it has an entry.
- **An amp with no gain steps is a mute switch,** so it does not take the output cut; the
  next stepped amp does. Otherwise a path through a DAC without an amp plays at full.
- **Amp caps may be the function group's.** A widget's own caps are valid only if it sets
  the override bit.
- **EAPD is in the pin caps** (`HDA_PINCAP_EAPD`), not the widget caps.
- **INTx may never arrive,** so `hda_tick()` refills the stream if the IRQ has been quiet
  for `HDA_PCM_POLL_MS`.
- **Output starts `HDA_OUTPUT_ATTEN_DB` below 0 dB,** and the keyboard's volume keys move
  it. There is no OS to answer them, so `ps2_process_scancode()` hands E0 30 / E0 2E / E0 20
  to `hda_volume_step()` / `hda_volume_mute_toggle()` and queues nothing. Each step is
  `HDA_VOLUME_STEP_DB` on every path's volume amp, from the amp's 0 dB point (never above)
  down to `HDA_VOLUME_MAX_ATTEN_DB`. This assumes the laptop's keys arrive as i8042
  scancodes, which Lenovo's usually do; it is unverified on the Yoga.

A USB boot holds the boot log for 8 seconds with the driver's findings on it, since there
is no COM1 to read them from: the codec and subsystem ids, whether a board fix applied
(`fix=`), and the pins driven (`pin=`, `pin2=`).
