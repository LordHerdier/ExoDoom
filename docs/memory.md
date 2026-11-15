# ExoDoom Memory Subsystem

**Last updated:** 20 Apr 2026 — reflects x86_64 migration

---

## Table of Contents

1. [Overview](#1-overview)
2. [Physical address space](#2-physical-address-space)
3. [Kernel image layout](#3-kernel-image-layout)
4. [Phase 1 — Multiboot mmap parsing](#4-phase-1--multiboot-mmap-parsing)
5. [Phase 2 — Bump allocator](#5-phase-2--bump-allocator)
6. [Phase 3 — Bitmap page allocator](#6-phase-3--bitmap-page-allocator)
6b. [Kernel heap](#6b-kernel-heap-scrum-25)
7. [Phase 4 — Virtual memory and paging](#7-phase-4--virtual-memory-and-paging)
8. [Phase 5 — LibOS heap](#8-phase-5--libos-heap)
9. [Doom memory requirements](#9-doom-memory-requirements)
10. [Design decisions and gotchas](#10-design-decisions-and-gotchas)

---

## 1. Overview

The memory subsystem is built in five sequential phases, each depending on the
last. The kernel starts with nothing but a stack and a bump pointer, then
progressively builds up the infrastructure needed to hand Doom a working
`malloc`.

```
Phase 1  mmap_init()       Parse multiboot memory map → usable/reserved regions
Phase 2  memory_init()     Bump allocator from &_bss_end → used for early boot allocs
Phase 3  page_alloc_init()        Bitmap page allocator (alloc_page / free_page) [Sprint 1]
Phase 3b kmalloc/heap_alloc()     Kernel heap, first-fit, backed by alloc_page [SCRUM-25]
Phase 4  vmm_init()        Kernel page tables from PMM pages + exo_page_map/-unmap [SCRUM-15/-35]
Phase 5  LibOS heap        first-fit allocator backed by exo_page_alloc [Sprint 3]
```

The two structures that bootstrap the PMM itself (the bitmap, the owner
table) are allocated from the bump allocator during boot and never freed;
page tables come from the PMM directly once it is up. Every other kernel
allocation past that point goes through the kernel heap (§6b) — `kmalloc()`
routes to it automatically once the PMM is live.

---

## 2. Physical address space

On QEMU with `-m 256M`, the physical address space looks like this at boot,
before the kernel does anything:

```
Physical address
0x00000000 ┌─────────────────────────────┐
           │  Real-mode IVT + BDA        │  ~1 KB  (BIOS interrupt vectors)
0x00000500 ├─────────────────────────────┤
           │  Free low memory            │  ~29 KB
0x00007C00 ├─────────────────────────────┤
           │  GRUB bootloader            │
0x00080000 ├─────────────────────────────┤
           │  BIOS data / EBDA           │  reserved
0x000A0000 ├─────────────────────────────┤
           │  VGA / VESA memory          │  384 KB  (0xA0000–0xFFFFF)
0x00100000 ├─────────────────────────────┤  ← 1M boundary
           │  (reserved gap)             │
0x00200000 ├─────────────────────────────┤  ← kernel load address
           │  Kernel image               │  ~512 KB typical
           │  .multiboot2                │
           │  .text                      │
           │  .rodata                    │
           │  .data                      │
           │  .bss                       │  ← &_bss_end marks end of image
           ├─────────────────────────────┤
           │  Bump allocator pool        │  grows upward from align_up(&_bss_end, 4K)
           ├─────────────────────────────┤
           │  WAD module                 │  freedoom2.wad, placed by GRUB
           │  (~12 MB for Freedoom2)     │
           ├─────────────────────────────┤
           │  Free physical RAM          │  available for page allocator
           │                             │
0x10000000 └─────────────────────────────┘  ← 256M top
```

The VESA framebuffer physical address is passed in `mb->framebuffer_addr` and is
typically in the range `0xFD000000`–`0xFF000000` on QEMU — above the 256M RAM
region, in the PCI MMIO aperture.

The multiboot mmap (from `mmap_init`) describes which ranges are usable RAM vs.
reserved. The page allocator must honour these boundaries and additionally
exclude the kernel image and WAD module regions.

---

## 3. Kernel image layout

Defined in `src/linker.ld`. The kernel is linked and loaded at **virtual address
2M** (`0x200000`). Pre-paging, virtual == physical (identity mapped by default
since GRUB loads the kernel at that physical address).

```
0x00200000  _load_start
            .multiboot2         ALIGN(8)     — MB2 magic, tags (framebuffer request, end)
            .text               BLOCK(4K)    — executable code
            .rodata             BLOCK(4K)    — read-only data (font table, const strings)
            .data               BLOCK(4K)    — initialised globals
_load_end
            .bss                BLOCK(4K)    — zero-initialised globals (zeroed by GRUB)
_bss_end                                    — bump allocator starts here (aligned up to 4K)
```

Key linker symbols used in C:

| Symbol        | Where used                               |
| ------------- | ---------------------------------------- |
| `_bss_end`    | `memory_init()` — base of bump allocator |
| `_load_start` | Future: PMM reservation of kernel pages  |
| `_load_end`   | Future: PMM reservation of kernel pages  |

The 16 KiB stack is in `.bss` (`stack_bottom` / `stack_top` defined in
`boot.s`). It is zeroed by GRUB as part of the BSS section.

---

## 4. Phase 1 — Multiboot mmap parsing

**Files:** `src/mmap.c`, `src/mmap.h`, `src/multiboot2.h` **Status:** ✅ Done
(SCRUM-6) **Called from:** `kernel_main` before `memory_init`

### What it does

GRUB populates a memory map in the Multiboot 2 info struct as a tag (type 6).
`mmap_init(mb)` uses `mb2_find_tag(mb, MB2_TAG_MMAP)` to locate the memory map
tag, then iterates entries using the tag's `entry_size` field and records up to
`MAX_MMAP_REGIONS` (32) entries in a static array.

```c
// src/mmap.h
typedef struct {
    uint64_t base;
    uint64_t length;
    uint32_t type;
} mmap_region_t;
```

Entry types:

| Value | Constant                  | Meaning                                  |
| ----- | ------------------------- | ---------------------------------------- |
| 1     | `MB2_MMAP_AVAILABLE`      | Usable RAM — page allocator can use this |
| 2     | `MB2_MMAP_RESERVED`       | Reserved — do not touch                  |
| 3     | `MB2_MMAP_ACPI_RECLAIM`   | ACPI reclaimable                         |
| 4     | `MB2_MMAP_ACPI_NVS`       | ACPI NVS                                 |
| 5     | `MB2_MMAP_BADRAM`         | Faulty RAM                               |

The Multiboot 2 memory map tag contains an `entry_size` field that specifies the
stride between entries. The walker advances by `entry_size` bytes per entry,
which is the correct way to handle varying entry sizes across firmware.

### Output

`mmap_get_regions(uint32_t* count)` returns a pointer to the static array and
writes the count. The page allocator (Phase 3) uses this to know which physical
ranges are safe to hand out.

### QEMU output (typical, `-m 256M`)

```
Multiboot memory map:
 base=0x0000000000000000 len=0x000000000009FC00 type=1 usable
 base=0x000000000009FC00 len=0x0000000000000400 type=2 reserved
 base=0x00000000000F0000 len=0x0000000000010000 type=2 reserved
 base=0x0000000000100000 len=0x000000000FEF0000 type=1 usable
 base=0x00000000FFFC0000 len=0x0000000000040000 type=2 reserved
```

The large usable region starting at 1M (`0x100000`) is where both the kernel and
all available RAM live. The page allocator will operate within this region,
minus the kernel image and WAD module.

---

## 5. Phase 2 — Bump allocator

**Files:** `src/memory.c`, `src/memory.h` **Status:** ✅ Done **Called from:**
`kernel_main` after `mmap_init`

### What it does

The bump allocator is the simplest possible allocator: a single pointer that
only moves forward. It is used exclusively during early kernel boot to allocate
permanent structures (the PMM bitmap, the IDT, page directory entries) before
the page allocator is ready.

```c
static uintptr_t placement_address = 0;

void memory_init(void) {
    if (placement_address != 0) return;
    placement_address = align_up((uintptr_t)&_bss_end, 0x1000);
}

void* kmalloc(size_t size) {
    if (placement_address == 0) memory_init();
    uintptr_t addr = placement_address;
    placement_address = align_up(placement_address + size, 0x1000);
    return (void*)addr;
}
```

### Properties

- **No `free`.** Allocations are permanent. This is intentional — everything
  allocated here is kernel infrastructure that lives for the life of the system.
- **Always 4K-aligned.** Every allocation is rounded up to the next 4K boundary.
  This makes it trivial to later map these regions into page tables since they
  are already page-aligned.
- **Thread-unsafe.** There is no locking. This is fine because interrupts are
  disabled during early boot when `kmalloc` is called.
- **`memory_base_address()`** returns the current `placement_address`, used for
  serial diagnostics and to tell the page allocator where bump-allocated data
  ends.

### What gets bump-allocated

| Allocation               | Size                                   | When         |
| ------------------------ | -------------------------------------- | ------------ |
| PMM bitmap (Phase 3)     | `total_pages / 8` bytes, rounded to 4K | `page_alloc_init()` |
| Page owner table (SCRUM-152) | `total_pages * 2` bytes, rounded to 4K | `page_alloc_init()` |

After Phase 3, this bump path is retired for everything except the two
allocations above — `page_alloc_init()` needs it to bootstrap the PMM before
`alloc_page()` exists to serve anyone else. Every later `kmalloc()` call
routes to the kernel heap instead (§6b, SCRUM-25); page tables `vmm_init()`
builds still come from `alloc_page()` directly (4K each, `PAGE_OWNER_KERNEL`),
bypassing the heap the same way they always have.

---

## 6. Phase 3 — Bitmap page allocator

**Files:** `src/page_alloc.c`, `src/page_alloc.h` **Status:** ✅ Done (SCRUM-7
bitmap allocator, SCRUM-152 ownership table); SCRUM-8 (region reservation) in
progress

### Design

The physical memory manager (PMM) tracks 4K pages using a flat bitmap stored in
bump-allocated memory. Each bit represents one physical page: `0` = free, `1` =
used.

```
total_pages  = (top of usable RAM) / 4096
bitmap_size  = ceil(total_pages / 8) bytes   — bump-allocated, 4K aligned
owners_size  = total_pages * sizeof(page_owner_t) bytes  — ditto (SCRUM-152)
```

For QEMU `-m 256M`: 256 MiB / 4K = 65,536 pages → 8,192 bytes (8 KB) bitmap,
plus a 131,072-byte (128 KB) owner table — `page_owner_t` is a `uint16_t`, so
the owner table dominates the bump-allocator budget at 16× the bitmap.

### API

```c
void   page_alloc_init(const struct mb2_info* mb); // build bitmap + owner table, reserve kernel/WAD
void*  alloc_page(void);              // KERNEL-owned page (kernel-internal use)
void   free_page(void* phys_addr);    // free a KERNEL page; detect + log double-free

// Ownership-aware API (SCRUM-152) — see "Ownership table" below.
void*        alloc_page_owned(page_owner_t owner);        // stamp owner on the page
int          free_page_owned(void* phys_addr, page_owner_t owner); // owner-checked free
page_owner_t page_owner(void* phys_addr);                 // query a page's owner

// Revocation API (SCRUM-156) — see "Revocation mark" below.
int          page_revoke_mark(void* phys_addr, page_owner_t owner);  // ask for it back
int          page_revoke_pending(void* phys_addr);        // is it marked?
int          page_reclaim(void* phys_addr, page_owner_t owner);      // take it back
uint32_t     page_reclaim_all(page_owner_t owner);        // sweep a whole context
```

(`alloc_page` / `free_page_checked` are thin `PAGE_OWNER_KERNEL` wrappers over
the owned variants.)

### Initialisation sequence

`page_alloc_init()` must be called after both `mmap_init()` and `memory_init()`:

1. Walk the mmap regions: for **every** `MULTIBOOT_MMAP_AVAILABLE` region
   above 1 MB (not just the first — SCRUM-158), give that region its own
   bitmap and owner table, up to `MAX_PAGE_REGIONS` regions (extras are logged
   and skipped, not fatal). `boot_carve()` places them in usable RAM below the
   boot map's 4 GiB, clear of the kernel, the multiboot info, every module and
   each other. They are not bump-allocated behind the kernel: on a UEFI map the
   first usable region can end a few MiB past it (0x800000 under OVMF), and at
   16 GiB the owner table alone is 8 MiB, which ran over the ACPI NVS behind
   it. Each bitmap starts fully zeroed (free); nothing is pre-marked used
   region-wide.
2. Re-mark as used: all pages covered by the kernel image (`_load_start` →
   `_bss_end`) and the bump allocator pool (up to `memory_base_address()`) —
   both inside the first registered region — the multiboot info struct, and
   the WAD multiboot module region. Each reservation resolves the pages it
   covers to whichever registered region actually contains them, so this
   still works when the kernel/bump-pool range and the WAD module land in
   different regions. This is SCRUM-8 (and its SCRUM-158 generalization).

After this, only genuinely free physical RAM — in any registered region — is
available for allocation. A page allocated via `alloc_pages_contig_owned()`
is still only ever contiguous *within* one region: two mmap regions are
physically separate spans of RAM, so a run can never be satisfied by
straddling a region boundary.

### `alloc_page`

Scans the bitmap for the first `0` bit, sets it to `1`, and returns
`page_index * 4096` as the physical address. Returns `NULL` if no pages are
free.

For efficiency the scanner should track a "next free hint" index rather than
always starting from bit 0, but a linear scan is correct and acceptable for the
current page count.

### `free_page`

Computes `page_index = (uintptr_t)phys_addr / 4096`, checks the bit is currently
`1` (double-free detection — logs to serial and returns without corrupting the
bitmap if it is `0`), then clears it.

### Ownership table (SCRUM-152)

The bitmap answers *is this page allocated*; it cannot answer *who may free or
map it*. That second question is what turns a physical `alloc`/`mmap` into an
exokernel **secure binding** (`docs/syscall_spec.md` §3.3, architecture.md §2).
So the PMM keeps a second array parallel to the bitmap and sharing its indexing:

```c
typedef uint16_t page_owner_t;      // 16-bit: room for the multi-LibOS future (SCRUM-147)
static page_owner_t* owners;        // owners[i] tags page i

#define PAGE_OWNER_FREE    0        // not allocated
#define PAGE_OWNER_KERNEL  1        // reserved kernel memory / kernel-internal alloc
#define PAGE_OWNER_LIBOS   2        // a LibOS context id (v1 uses this single id)

#define PAGE_OWNER_REVOKED 0x8000   // revocation mark (SCRUM-156), see below
#define PAGE_OWNER_ID_MASK 0x7FFF   // the owner id is the low 15 bits
```

- The table is carved right after the bitmap in `page_alloc_init` and
  zero-initialised to `PAGE_OWNER_FREE`. Its own backing is reserved and tagged
  `KERNEL` like the kernel image — it is never handed out.
- `reserve_region` stamps every page it marks used as `PAGE_OWNER_KERNEL`
  (kernel image, bump pool, WAD module), keeping the bit and the tag in step.
- `alloc_page_owned(owner)` sets the free bit **and** stamps `owner`.
  `alloc_page()` is `alloc_page_owned(PAGE_OWNER_KERNEL)`, so kernel-internal
  pages (e.g. future page tables) can never be freed by a LibOS.
- `free_page_owned(addr, owner)` enforces the tag and returns an ABI-agnostic
  status; the syscall layer (`src/syscall_mem.c`) maps it to an `EXO_E*` code:

  | condition | `free_page_owned` | `exo_page_free` |
  | --- | --- | --- |
  | unaligned / out-of-range address | `PAGE_FREE_EINVAL` | `-EXO_EINVAL` |
  | page bit clear (double free / never allocated) | `PAGE_FREE_EINVAL` | `-EXO_EINVAL` |
  | allocated but owned by KERNEL / another LibOS | `PAGE_FREE_EPERM` | `-EXO_EPERM` |
  | owned by the caller | `PAGE_FREE_OK` (tag → FREE) | `0` |

The "current context" a syscall handler stamps/checks comes from
`syscall_current_context()` (`src/syscall.c`), which returns `PAGE_OWNER_LIBOS`
in v1 and is the hook the SCRUM-147 scheduler will make context-aware. Enforcing
the same tag in `exo_page_map`/`exo_page_unmap` is SCRUM-153; framebuffer
binding is SCRUM-154; reclaiming a terminating context's pages on `exo_exit` is
SCRUM-155.

### Revocation mark (SCRUM-156)

The ownership table answers *who holds this page*. Revocation adds one more
state to it: **the kernel has asked for this page back**. The mark is the top
bit of the tag, so it costs no extra memory and no second array:

```c
owners[i] = PAGE_OWNER_LIBOS | PAGE_OWNER_REVOKED;   // asked for, still owned
```

The low 15 bits still name the owner, which is the whole point — a page under
revocation is *still that context's page* until the kernel takes it, so it stays
readable, writable, freeable by its owner and (SCRUM-153) mappable. Two
consequences for anyone editing `page_alloc.c`:

- **Every ownership comparison masks the bit off first** (the file's
  `owner_id()` helper). A raw tag compare would read a marked page as owned by
  a context nobody can name, and `free_page_owned()` would answer `-EPERM` to
  the page's own owner — making it impossible for a LibOS to comply with the
  request it was just handed.
- **Compliance is free.** `free_page_owned()` resets the tag to
  `PAGE_OWNER_FREE`, which clears owner and mark in one store, so a returned
  page leaves no revocation state to reconcile.

The entry points, all of which resolve the address and check ownership through
one shared helper so a reclaim can never apply a looser rule than the mark did:

```c
int      page_revoke_mark(void* addr, page_owner_t owner);    // phase 1: ask
int      page_revoke_clear(void* addr, page_owner_t owner);   // withdraw the ask
int      page_revoke_pending(void* addr);                     // is it marked?
int      page_reclaim(void* addr, page_owner_t owner);        // phase 3: take it
uint32_t page_reclaim_all(page_owner_t owner);                // sweep one context
uint32_t page_count_owned(page_owner_t owner);                // accounting
```

`page_reclaim` returns `PAGE_REVOKE_ENOENT` — not success — when `owner` no
longer holds the page, so a reclaim can never free a frame that has since been
handed to another context.

`PAGE_OWNER_KERNEL` and `PAGE_OWNER_FREE` are refused as the *holder* argument
by all four: `page_reclaim_all` guards them directly, and the other three
through the shared `owned_page_index()`. The check must precede the ownership
compare, since each id would otherwise pass it — `FREE` matches every free
page's tag and `KERNEL` every reserved page's. Miss it on the single-page path
and `page_reclaim(kp, PAGE_OWNER_KERNEL)` returns the bitmap, this owner table
or the kernel image to the pool, and the kernel's own `free_page()` then
double-frees it.

The protocol that sequences these — and the framebuffer's equivalent — lives in
`src/revoke.c`; `docs/syscall_spec.md` §3.6 is the design note.

### Page accounting (QEMU `-m 256M`)

```
Total pages:       65,536   (256 MiB)
Low 1M reserved:     256   (BIOS/VGA)
Kernel image:         ~128   (~512 KB)
Bump pool:            ~16   (bitmap + early structs)
WAD module:         ~3,072   (~12 MB for Freedoom2)
──────────────────────────
Available to alloc: ~62,064  (~242 MiB)
```

---

## 6b. Kernel heap (SCRUM-25)

**Files:** `src/heap.c`, `src/heap.h`, `src/memory.c` **Status:** ✅ Done
**Called from:** `kmalloc`/`kfree`/`krealloc` (`src/memory.c`), once the PMM is
live

### What it does

A first-fit, segmented free-list allocator backed by `alloc_page()`. This is
the kernel-internal heap (Sprint 3) — distinct from the LibOS-side heap in
§8 below, which is Sprint 4 and backed by the `exo_page_alloc` syscall instead
of a direct PMM call.

`kmalloc()`'s original bump-pointer behavior (§5) remains for any call made
before the PMM is up, since the heap depends on `alloc_page()`. A normal boot
makes none: `page_alloc_init()` places its own bitmap and owner table. Once
`page_alloc_is_live()` is true, `kmalloc()` hands off to `heap_alloc()`
instead, and `kfree()`/`krealloc()` become available. A pointer into the bump
region is permanent kernel infrastructure and is refused by `kfree`/`krealloc`
rather than freed.

### Segments

A "segment" is one run of physically contiguous pages. `alloc_page()` scans
its bitmap forward from index 0, so pages come back adjacent as long as
nothing lower has since been freed — true for a heap that only ever grows,
but not guaranteed once page-freeing lands elsewhere, so segment growth
checks contiguity explicitly: a non-adjacent page starts a new segment
instead of assuming one. First-fit search walks every block in every
segment; a block's `size` never spans a segment boundary, and coalescing
only ever merges blocks within the same segment (its `next`/`prev` pointers
never cross one). A segment's own bookkeeping lives in the first bytes of its
first page, immediately followed by that page's first block header — no
separate metadata allocator is needed to bootstrap it.

### Properties

- Allocations are 16-byte aligned; the acceptance criterion ("aligned
  pointers") this ticket was written against.
- `heap_alloc` grows the heap one page at a time via `alloc_page()` and
  retries the first-fit search, so a multi-page allocation triggers several
  growth-and-retry passes rather than one bulk reservation — simple and
  correct, not throughput-optimized; revisit if profiling later shows it
  matters.
- `heap_free` coalesces with both neighbours in the same segment.
- Freed pages are never returned to the PMM (no segment ever shrinks) — out
  of scope for SCRUM-25's acceptance criteria; a future ticket if heap
  fragmentation or memory pressure makes it worth the complexity of partial-
  segment frees.
- A single-page segment can get stranded: its first block is only
  `4096 - 32 - 32 = 4032` bytes, so a request above that can never be served
  from a segment created to satisfy it. This happens when `alloc_page()`
  hands back a page that isn't contiguous with `heap_growth_cursor`, which
  becomes routine once `exo_page_free`/revoke start returning low pages to
  the PMM. Since segments are never freed (see above), a stranded segment
  stays stranded — self-limiting (growth just keeps retrying until it finds
  a contiguous run) rather than a hang, but a slow waste of memory.
- Not thread/interrupt-safe — no locking, consistent with the rest of the
  allocator stack (`page_alloc.c` has none either); fine while allocation
  only ever happens from kernel code running with a single execution
  context.

### Accounting and the stress audit (SCRUM-27)

`heap_get_stats()` fills a `heap_stats_t` by walking every block of every
segment, and `heap_report("label")` prints one line of it to COM1. There are
no running counters behind them — the walk is O(blocks), so both belong in
boot diagnostics and tests, never in an allocation path.

Every byte count is **payload**, excluding block headers, which makes
`total_bytes` deliberately not invariant: splitting a block carves a new
header out of it and costs `sizeof(block_t)` of payload, and coalescing the
two gives exactly that back. A snapshot is therefore only meaningful next to a
snapshot of a comparable state. `used_bytes`/`used_blocks` are the exception —
split and coalesce never move them — which is why a leak check keys on those
and not on `free_bytes` whenever the heap may have grown in between.

`tests/kernel/test_heap_stress_k.c` is the audit built on it. Two shapes of
load, each breaking something different:

- **churn** — 10,000 alloc/free cycles over a 128-slot rolling working set, so
  every free has live neighbours on both sides. This is what leans on
  split/coalesce and the free-list bookkeeping.
- **peak** — 10,000 blocks live *simultaneously* (varied sizes, 8–3719 bytes,
  weighted small), then freed in a scattered order via a stride coprime with
  the count. This is what forces repeated `heap_grow_one_page()` and then
  proves coalescing reassembles the heap instead of leaving fragments.

Both run twice from one PRNG seed, so the second pass replays the first byte
for byte. That is what makes "consistent free memory before and after"
checkable at all: the first pass is a **warm-up** that lets the heap reach its
high-water mark, and the second must then fit entirely inside it. Comparing
across the *first* pass would only measure growth, which is not a leak.

Observed under QEMU `-m 256M`:

```
heap[before]:        free=28416    used=0 total=28416    blocks=4/0 seg=4 pages=7
heap[after warm-up]: free=4218624  used=0 total=4218624  blocks=4/0 seg=4 pages=1030
heap[after]:         free=4218624  used=0 total=4218624  blocks=4/0 seg=4 pages=1030
free delta across measured pass = 0 bytes, pages taken = 0
```

Four free blocks across four segments, before and after — 20,000 allocations
leave the free list exactly as they found it, with no fragmentation and no
page taken that the warm-up had not already paid for.

Two notes for anyone changing the load:

- The size mix tops out at 3719 bytes on purpose, under the 4032 a freshly
  created single-page segment has to offer. A larger request cannot be served
  by a segment created to satisfy it, so if `alloc_page()` ever returned
  non-contiguous pages, `heap_alloc()`'s growth loop would keep taking pages
  until the PMM ran dry — the stranded-segment case in **Properties** above.
  Multi-page allocations are covered separately by `test_heap_k.c`.
- The suite is the most expensive one in the run (~2.5 s of the ~6 s QEMU
  boot). CI kills QEMU at 30 s; see `docs/testing.md`.

### The libc face: `malloc`/`free`/`realloc` (SCRUM-30)

`src/stdlib.c` gives this heap its standard-library names. `malloc` is
`kmalloc`, `free` is `kfree`, `realloc` is `krealloc` — thin forwarding
functions with no pool, no bookkeeping and no policy of their own, so
everything above about alignment, coalescing and growth applies unchanged to
code that calls `malloc`.

Two consequences worth keeping in mind:

- **`malloc` before `page_alloc_init()` returns permanent memory.** `kmalloc`
  bump-allocates until the PMM is live, and `kfree` refuses a pointer into
  that bump region with a serial warning rather than corrupting the PMM
  bitmap or owner table (see §5). Nothing on the boot path does this today —
  Doom's allocations all happen long after the PMM comes up — but it is the
  one ordering rule the wrappers inherit.
- **There is exactly one heap right now, shared by kernel and LibOS.** The
  v1 LibOS still runs on the kernel's own address space (SCRUM-47), so its
  `malloc` and the kernel's `kmalloc` hand out from the same free lists. §8
  is where that stops being true.

---

## 7. Phase 4 — Virtual memory and paging

**Files:** `src/vmm.c`, `src/vmm.h`, `src/fault.c`, `src/fault.h`
**Status:** ✅ Done (SCRUM-15 — kernel page tables; SCRUM-35 —
`exo_page_map`/`exo_page_unmap` on top of them; SCRUM-17 — page fault handler);
SCRUM-16 (per-region permissions, WAD read-only) still to do

### Overview

x86_64 long mode uses **4-level paging**: PML4 → PDPT → PD → PT. Each table
is 4 KB with 512 64-bit entries. The boot trampoline in `boot.s` sets up an
initial identity map using 2 MB pages (skipping the PT level):

```
Virtual address (x86_64, 48-bit canonical):
 47    39 38    30 29    21 20    12 11       0
 ┌──────┬──────┬──────┬──────┬──────────────┐
 │PML4  │PDPT  │ PD   │ PT   │   offset     │
 │9 bits│9 bits│9 bits│9 bits│  12 bits      │
 └──────┴──────┴──────┴──────┴──────────────┘
```

With 2 MB pages (PS bit set in PD entries), the PT level is skipped and the
offset is 21 bits, giving 512 × 2 MB = 1 GB per PD.

`CR3` holds the physical address of the PML4. Writing `CR3` flushes the TLB.

### Two maps, in order

There are two identity maps in the boot, and it matters which one is live:

1. **The boot map** (`boot.s`, described next) — a static 4 GB map in `.bss`
   that exists only to get long mode running.
2. **The kernel map** (`vmm_init()`, SCRUM-15) — built from PMM pages once the
   allocator is up, and loaded into `CR3` in `kernel_main` before the `TESTING`
   branch. From that point on it is the map everything runs against, the ring-3
   probe included.

### Boot-time mapping (done in boot.s trampoline)

The trampoline builds a 4 GB identity map before entering long mode:

1. PML4[0] → PDPT
2. PDPT[0..3] → PD0..PD3
3. Each PD contains 512 entries mapping 2 MB pages (total: 4 × 512 × 2 MB = 4 GB)
4. Page table memory (24 KB) lives in BSS, 4K-aligned

This maps the entire 32-bit address space including the framebuffer (typically
at ~0xFD000000 in the PCI MMIO aperture).

#### U/S bit: supervisor-only, except in test builds (SCRUM-32)

The links and PDEs above are written **without** the U/S bit, so nothing in the
identity map is reachable from ring 3. That is the shipped behaviour and the
right default.

TESTING builds are the exception. `docker/scripts/build.sh` assembles `boot.s`
with `--defsym RING3_PROBE=1`, which sets U/S at *every* level (`0x07` on the
links, `0x87` on the 2 MB PDEs) — the ring-3 syscall probe in
`tests/kernel/ring3_probe.s` cannot execute a single instruction otherwise, and
the U/S bit is only honoured when set at all four levels of the walk.

This is not left to convention. `boot.s` exports the two flag words it
actually used as absolute symbols (`boot_pt_link_flags`, `boot_pt_leaf_flags`,
costing no space in the image), and `build.sh` step `[1b/6]` asserts they match
the build variant — supervisor-only unless `TESTING=1`. A shipped kernel that
somehow acquired the U/S bit fails the build rather than shipping, and a test
kernel that lost it fails loudly instead of triple-faulting into an
unexplained CI timeout. Do not delete those symbols; the check depends on them.

The consequence is blunt: in a test build, all 4 GB of *this* map — the boot
map `boot.s` builds to reach long mode, live only until `vmm_init()` replaces
it — is readable and writable from CPL 3, including kernel text and the page
tables themselves. That is harmless in practice: nothing ever executes at
CPL 3 against the boot map, since `vmm_init()` loads its own `CR3` before
`run_tests()` runs. The map that actually matters is the kernel map below,
and SCRUM-55 tightens *that* one back to supervisor-only — see its own
section.

### The kernel map (`vmm_init`, SCRUM-15)

The boot map is a scaffold, not an address space. It is static (its tables are
`.bss`, not pages the PMM knows about, so nothing can be mapped or unmapped at
runtime), blanket (4 GB of address space, most of which does not exist), and
uniform (one permission for everything). `vmm_init(mb, fb)` replaces it with
tables built from `alloc_page()` pages and loads `CR3` with the result.

What it maps, all identity (virtual == physical), in this order:

| Region | Granularity | Why |
| --- | --- | --- |
| `0x1000`–`0x100000` | 4 KiB | low memory; BIOS/VGA structures |
| `_load_start` → `memory_base_address()` | 4 KiB | kernel image + bump pool (the PMM bitmap and owner table live here) |
| every `MB2_MMAP_AVAILABLE` region | 2 MiB where aligned, else 4 KiB | the PMM pool — page tables included — the WAD module, and normally the multiboot info |
| the multiboot info struct | 4 KiB | firmware may place it outside a usable region, and the kernel reads it after the switch |
| `fb->addr` → `+ pitch × height` | 2 MiB / 4 KiB | the framebuffer sits in the PCI MMIO hole above RAM, so no mmap region covers it — without this the console dies the instant `CR3` is loaded |

Two deliberate omissions:

- **Page 0 is left unmapped.** A NULL dereference faults instead of silently
  reading the interrupt vector table. That fault is still fatal — SCRUM-17
  turned it into a reported halt (CR2, error code, faulting RIP) rather than a
  silent loop, but there is nothing to recover *to* until a LibOS exists to
  terminate.
- **No `NX`.** Bit 63 is reserved while `EFER.NXE` is clear and faults the
  walk. Enabling NXE and marking non-text mappings NX belongs with the
  per-section permissions in SCRUM-16.

On QEMU `-m 256M` with a 1024×768 framebuffer the whole map costs **8 pages
(32 KiB)** of PMM memory — one PML4, one PDPT, two PDs, and four page tables
for the 4 KiB regions; the 254 MB of RAM above 2 MB is 2 MiB leaves. The count
is printed to serial and to the boot console (`vmm_table_pages()`).

Tables are allocated with `alloc_page()`, i.e. `PAGE_OWNER_KERNEL`, so a LibOS
calling `exo_page_free` on one gets `-EXO_EPERM` (SCRUM-152). That is not
incidental: page tables are the one resource where a stray free is
unrecoverable.

#### U/S again: the kernel map is supervisor-only in every build (SCRUM-55)

`vmm.c`'s `KERNEL_MAP_USER` used to mirror `boot.s`'s blanket `-DTESTING`
gate — the reasoning above applied to the kernel map too, because
`tests/kernel/ring3_probe.s` and `tss_fault_probe.s` predate SCRUM-48's
per-LibOS address spaces and execute directly against the kernel's own
tables rather than a copied-in LibOS window the way every later probe does.
That made real isolation untestable: `vmm_create_address_space()` shares
`kernel_pml4[0]` with every address space it builds (see "Address spaces
beyond the kernel's own" below), so a fresh LibOS window saw the *same*
open kernel range the kernel's own map did.

SCRUM-55 closes it. `KERNEL_MAP_USER` is `0` unconditionally now, and
`vmm_init()` separately calls `expose_ring3_legacy_probes()` (`src/vmm.c`)
to re-flag just those two probes' own code ranges — not their stacks, since
neither probe ever pushes to one — as the sole, explicitly-scoped exception.
Everything else the kernel map covers, `tests/kernel/test_kernel_mem_fault_k.c`
now asserts is genuinely off-limits: a real LibOS address space built via
`libos_build_image()` takes a *protection* `#PF` (present, not not-present)
reading or writing `_load_start`, the kernel image's own base.
`tests/kernel/test_vmm_k.c` asserts both halves — ordinary kernel text is
supervisor-only, and the two named legacy probes are the only exception.

#### API

```c
int  vmm_init(const struct mb2_info *mb, const struct mb2_tag_framebuffer *fb);
int  vmm_map_page(uint64_t vaddr, uint64_t paddr, uint64_t flags);
int  vmm_map_range(uint64_t vaddr, uint64_t paddr, uint64_t size, uint64_t flags);
int  vmm_unmap_page(uint64_t vaddr);
int  vmm_translate(uint64_t vaddr, uint64_t *paddr_out, uint64_t *flags_out);
uint64_t vmm_kernel_pml4(void);
uint32_t vmm_table_pages(void);
```

Status codes are ABI-agnostic like the PMM's (`VMM_OK`, `VMM_ENOMEM`,
`VMM_EINVAL`, `VMM_EEXIST`, `VMM_ENOENT`); the syscall layer maps them to
`EXO_E*` when SCRUM-153 exposes mapping to a LibOS.

Three behaviours worth knowing before building on this:

- **`vmm_map_page` splits 2 MiB leaves on demand.** Mapping a single 4 KiB page
  inside a bulk-mapped region replaces the leaf with a page table describing
  the same 512 pages, then edits the one entry — the neighbours keep their
  mappings. This is what lets `exo_page_map` (SCRUM-153) hand a LibOS one page
  out of a region the kernel mapped in bulk.
- **Remapping is idempotent, repointing is refused.** Mapping an address that
  already resolves to the same physical page succeeds (and updates flags);
  pointing it somewhere else returns `VMM_EEXIST`. Unmap first if that is what
  you meant.
- **Empty page tables are not reclaimed** on unmap. Proving all 512 entries are
  clear on every unmap costs more than the page is worth for a map that is
  built once; per-LibOS address spaces tear down whole trees instead
  (SCRUM-155).

`vmm_init` verifies that the kernel text, the current stack, the PML4, the
multiboot info and the framebuffer all translate correctly **before** writing
`CR3`, and on failure leaves the boot map live and returns an error, so a
missing mapping surfaces as a serial diagnostic rather than a triple fault with
nothing on the wire.

### ACPI tables are not mapped (SCRUM-250)

`vmm_init` maps only low memory, the kernel image, usable RAM and the
framebuffer. ACPI-reclaimable and reserved memory — where the firmware tables
live — is **not** in the kernel map, so dereferencing a table pointer after
`vmm_init` page-faults. `acpi_init()` therefore runs before `vmm_init`, on the
boot map, and copies what later callers need (`docs/drivers/acpi.md`).

### Still to come (SCRUM-16, SCRUM-48)

1. Per-section kernel permissions: `.text` read-execute, `.rodata` read-only,
   everything else NX (needs `EFER.NXE`).
2. The WAD module mapped read-only.
3. Per-LibOS address spaces: a second PML4 with the kernel half shared.

### Exokernel syscalls

Three syscalls expose page management to the LibOS, implemented in
`src/syscall_mem.c` on top of the primitives above (SCRUM-34, SCRUM-35):

```c
// Allocate one 4K physical page; returns physical address or -ENOMEM
int64_t exo_page_alloc(void);

// Map a physical page at a virtual address in the caller's address space
// flags: EXO_PAGE_READ | EXO_PAGE_WRITE | EXO_PAGE_USER | EXO_PAGE_EXEC
int64_t exo_page_map(uint64_t vaddr, uint64_t paddr, uint32_t flags);

// Unmap a virtual page (does not free the physical page)
int64_t exo_page_unmap(uint64_t vaddr);
```

`exo_page_free` frees the physical page back to the PMM without unmapping it —
the LibOS is expected to call `exo_page_unmap` first.

Both mapping calls are ownership-checked (SCRUM-153) — `exo_page_map` refuses
any `paddr` the caller neither owns nor holds the framebuffer binding for — and both confine `vaddr`
to the **LibOS window**, `[EXO_USER_VA_BASE, EXO_USER_VA_END)` = `[64 TiB,
128 TiB)`. While there is one address space shared with the kernel, a LibOS
that owns a page must still be unable to install it over kernel text; anything
outside the window is `-EXO_EPERM`.

The base is 64 TiB rather than something closer because §7's map is an
*identity* map — every usable RAM region is mapped at `vaddr == paddr`, so any
window starting below the top of physical memory overlaps kernel mappings. See
`docs/syscall_spec.md` §3.7.

### LibOS address space

Each LibOS gets its own PML4 (allocated from the kernel PMM). The kernel is
mapped into the upper portion of every LibOS address space (ring 0 only, not
user-accessible) so that syscall entry doesn't require a separate PML4 switch.
The LibOS's own code, heap, and stack live in the lower virtual address range.
The full 64-bit virtual address space provides ample room for separation.

**The primitives (SCRUM-48).** `vmm_create_address_space()` builds a real
per-LibOS PML4, sharing the kernel's own PML4[0] link so kernel memory needs no
synchronisation between address spaces; `vmm_destroy_address_space()` tears it
down; `vmm_switch_address_space()` loads CR3. A `page_owner_t`-keyed registry
(`vmm_bind_address_space()` / `vmm_address_space_for()`) records which context
runs on which root, and `exo_page_map`/`exo_page_unmap` in `src/syscall_mem.c`
already resolve the caller's root through it. The context table
(`src/context.c`, `docs/architecture.md` §7 "Multi-application") deliberately does not duplicate
that binding — `vmm.c`'s registry stays the single source of truth for which
PML4 a context runs on. How an image is placed into one of these address
spaces, and where, is `docs/libos-authoring.md` §4 and `src/libos_launch.h`.
The per-syscall ownership and VA-window rules (`may_map_phys()` and friends)
are `docs/syscall_spec.md` §3.3 and §3.7.

### Page fault handler (SCRUM-17) ✅

Vector 14 is handled by `pf_stub` (`src/isr.s`) → `page_fault_handler()`
(`src/fault.c`). The stub saves all 15 GPRs in the layout `exception_frame_t`
describes, hands the frame to C, and the handler reports to COM1 and halts:

```
=== PAGE FAULT (#PF, vector 14) ===
  cr2:       0x0000400000005000
  error:     0x0000000000000002  (not-present write supervisor)
  rip:       0x0000000000202BC1
  cs:rsp:    0x0000000000000008:0x0000000000222F10
  rflags:    0x0000000000010087
  mapping:   none (no present entry along the walk)
  context:   ring 0 (kernel) -- fatal
=== halted ===
```

Three things are worth knowing about it:

- **The `mapping:` line walks the live tables** via `vmm_translate()`. That is
  what separates "faulted at X" from "faulted at X, which is unmapped" and from
  "…which is mapped, but supervisor-only" — the distinction that decides
  whether a future ring-3 fault is a missing mapping or a protection failure
  (SCRUM-48/55/56).
- **`idt_init()` now runs early**, right after `memory_init()` and above the
  `TESTING` branch, so a fault during `page_alloc_init()`, `vmm_init()` or the
  test suite is reported rather than looped on.
- **Ring-3 faults reach it now, but nothing acts on the report yet.** The
  handler classifies by the saved `CS`'s CPL and prints which ring faulted.
  Before SCRUM-46, this arm was dead code: no TSS was loaded anywhere in the
  kernel, and with `idt_set_gate` leaving `IST` at 0, a fault taken at CPL 3
  had no `RSP0` to switch to — the CPU raised `#GP`, then `#DF`, needing the
  same stack switch, and the machine triple-faulted before `pf_stub` ran.
  `src/tss.c`'s `tss_init()` now loads a TSS with a valid `RSP0`
  (`tests/kernel/test_tss_k.c` drives a real CPL-3 fault to prove it), and
  SCRUM-47's `src/libos_launch.c/h` launches real ring-3 code on its own
  address space rather than the kernel's, so the arm is exercised for real
  (`tests/kernel/test_libos_launch_k.c`). Terminating the faulting LibOS
  through `revoke_all()` instead of just reporting and halting is still
  unbuilt policy on top.

Not covered, for the same reason: a fault taken on a corrupt or unmapped stack
still double-faults, because the handler runs on whatever stack was live. The
recursion guard catches the ordinary case — a fault raised while reporting a
fault — but cannot rescue a bad `RSP`.

---

## 8. Phase 5 — LibOS heap

**Files:** `src/libos_page_alloc.c/h` (SCRUM-37, ✅ Done);
`src/libos_heap.c/h` (SCRUM-38, ✅ Done)
**Status:** ✅ Sprint 3, both layers done

### Design

The LibOS heap is a **first-fit free-list allocator** that grows by requesting
pages from the kernel via `exo_page_alloc`. It lives entirely in user space —
the kernel has no knowledge of it beyond handing out physical pages.

> **What `malloc` does depends on which build it's compiled into (SCRUM-51).**
> `src/stdlib.c`'s `malloc`/`free`/`realloc` are gated on `#ifdef EXO_KERNEL` —
> the kernel heap (§6b) when defined (every kernel `.c` compile, and every
> `tests/kernel/*.c` suite compiled through the shared loop), this allocator
> (`libos_heap_alloc`/`_free`/`_realloc`) when not. The "not" case is the ring-3
> LibOS link target `tests/kernel/libc_shim_probe/` builds (see `docs/architecture.md` §9 and
> §7) — the same target SCRUM-173 introduced for a
> single throwaway probe function, now also carrying the real
> `src/stdlib.c`/`src/stdio.c`/`src/string.c`/`src/ctype.c`. `libos_page_alloc.c`
> itself is gated the same way — see the next paragraph, updated by SCRUM-51.

```
LibOS malloc(size):
    1. Search free list for a block >= size
    2. If found: split if significantly larger, return pointer
    3. If not found: exo_page_alloc() + exo_page_map() to extend heap
       then add new region to free list and retry
```

`free(ptr)` adds the block back to the free list and coalesces adjacent free
blocks to reduce fragmentation.

`realloc(ptr, size)` is implemented as `malloc(size)` + `memcpy` + `free(ptr)` —
no in-place resize for the initial implementation.

### SCRUM-37: `libos_page_alloc`/`libos_page_free`

The page-granularity layer above is done: `libos_page_alloc()` calls
`EXO_SYS_PAGE_ALLOC` then `EXO_SYS_PAGE_MAP` to place the new page at a fresh
virtual address in `[LIBOS_HEAP_VADDR_BASE, LIBOS_HEAP_VADDR_BASE +
LIBOS_PAGE_ALLOC_MAX_PAGES * 0x1000)` — 16 MiB of window starting 16 MiB into
the LibOS window, clear of the fixed `libos_launch` region (the
`EXO_KERNEL` build uses a disjoint window 32 MiB in: it maps into the *calling*
LibOS's address space when `doom_wad_disk_get()` mounts the IWAD volume during
`exo_launch`, and sharing the base collided with the shell's own heap, failing
`doom`/`wadview` after `mkfs` with `libos_heap: out of pages`) — and
`libos_page_free()` reverses it (`EXO_SYS_PAGE_UNMAP` then
`EXO_SYS_PAGE_FREE`). A small parallel array tracks each slot's physical
page (mirroring `page_alloc.c`'s own bitmap-PMM shape, one entry per page
rather than per byte), with a LIFO free list so returned slots are reused
before the high-water mark grows further.

**Which call convention it uses now depends on which build it's compiled
into, the same `#ifdef EXO_KERNEL` gate as `malloc` above (SCRUM-51).** Under
`EXO_KERNEL` it still calls `exo_syscall_dispatch()` directly rather than the
inline `syscall`-instruction stubs in `exo_syscall.h`: those stubs return via
`sysretq`, which *unconditionally* forces CPL 3 — `src/syscall_entry.s` spells
this out: "the CPU does not consult RCX/R11 for anything but RIP and RFLAGS."
`syscall` itself doesn't care what privilege level issued it, but there is no
matching leniency on the way out: code that must resume at CPL 0 after the
call — this file, when linked into the kernel binary for its own SCRUM-37/-38
unit tests — silently drops to ring 3 for everything that runs afterward if
it uses the real stub. This was found the hard way: an earlier version of
this file called the stubs directly unconditionally, and the very next KUnit
suite after it hung the whole run past the 30s CI ceiling instead of failing
cleanly. Calling `exo_syscall_dispatch()` is a plain C call with no CPL
transition, and is the same convention `test_syscall_mem_k.c` and
`test_syscall_serial_k.c` already use to test a handler from kernel context —
it proves the same handler-side behavior (ownership stamps, page-table
effects, error codes) without the hazard.

Under the ring-3 LibOS link target (NOT `EXO_KERNEL`), this file now calls
the real inline stubs — `exo_page_alloc()`/`exo_page_free()`/`exo_page_map()`/
`exo_page_unmap()` — because the hazard above no longer applies: code compiled
for that target already runs at CPL 3 (it got there via `libos_enter()`), so
a stub's `sysretq` keeps it exactly where it already was. This is what SCRUM-51
actually needed the SCRUM-173 link target *for*: proving `malloc` works from
ring 3 through a real `syscall`, not through an in-process call dressed up to
look like one. One consequence worth knowing: `exo_page_map`'s handler resolves
"the caller's address space" via `syscall_current_context()`
(`src/syscall.c`), hardcoded in v1 to the single id `PAGE_OWNER_LIBOS` — so
anything exercising this path from a *real* ring-3 syscall must be launched
under that exact id, not a distinct per-test sentinel, or the mapping lands in
the kernel's own page tables instead of the address space actually loaded in
CR3. `tests/kernel/test_libc_shim_probe_k.c` is the first suite that matters
for, and its own comment (and `tests/kernel/libos_test_common.h`'s) explains
the save/restore dance that keeps this from disturbing every other suite,
which still expects `PAGE_OWNER_LIBOS` bound to the kernel's own map.

### SCRUM-38: `libos_heap`

The byte-granularity layer on top is also done: `src/libos_heap.c` is
`src/heap.c`'s first-fit, segmented free-list algorithm verbatim, with the
page source swapped for `libos_page_alloc()` (SCRUM-37) in place of
`alloc_page()`. The one other substitution is what "contiguous" means for
segment growth: `heap.c` checks *physical* adjacency between successive
`alloc_page()` calls, this file checks *virtual* adjacency between
successive `libos_page_alloc()` calls — sound because nothing (this file
included) ever calls `libos_page_free()` in steady state, so growth only
ever bumps the page allocator's high-water mark forward. Like `heap.c`,
segments here never shrink: a freed block stays in its segment's free list
rather than the underlying page going back to `libos_page_alloc()`.

`libos_heap_alloc`/`_free`/`_realloc` and the `libos_heap_get_stats`/
`_report` accounting pair mirror `heap.c`'s API 1:1 under new names —
deliberately not a shared engine with `heap.c`, since that file is
hard-wired to `alloc_page()` and parameterizing it over a page source is
more refactor than either ticket needs. `tests/kernel/test_libos_heap_k.c`
mirrors `test_heap_k.c`'s correctness suite plus a scaled-down version of
`test_heap_stress_k.c`'s churn+peak, warm-up+measured leak audit (500
ops/blocks instead of 10,000 — each page grow here costs two real
dispatcher round trips through `libos_page_alloc()` rather than one
bitmap-scan `alloc_page()` call, so the load is sized down against
`docs/testing.md`'s 30s CI ceiling rather than reused unchanged). Measured
at 500/500: a single 51-page segment, zero fragmentation, zero pages taken
between the warm-up and measured passes — the virtual-contiguity assumption
above held throughout.

### Sizing

Doom's heap requirements are well-defined (see `docs/syscall-spec.md` §5):

| Allocation                    | Size                         |
| ----------------------------- | ---------------------------- |
| Zone allocator (`I_ZoneBase`) | 6 MiB (one `malloc` call)    |
| `DG_ScreenBuffer`             | ~1 MiB (640 × 400 × 4 bytes) |
| Scattered small allocs        | < 100 KB                     |
| **Total**                     | **~8 MiB safe**              |

The LibOS page allocator needs to request approximately 2,048 pages (8 MiB) from
the kernel over its lifetime. This is well within the ~62,000 pages available on
a 256M QEMU VM.

---

## 9. Doom memory requirements

Understanding how Doom uses memory helps size the allocator correctly and avoid
surprises.

### Zone allocator

Doom has its own internal memory manager (`Z_Malloc` / `Z_Free`) that manages a
large contiguous zone. It calls `I_ZoneBase()` once at startup, which calls
`malloc(6 MiB)`. All game data — level geometry, textures, sprites, sounds,
intermission screens — is allocated from this zone. The zone manager handles
fragmentation internally using a doubly-linked block list.

If the 6 MiB `malloc` fails, Doom retries with decreasing sizes until `MIN_RAM`
(also 6 MiB) — at which point it prints a fatal error and exits. On a 256 MiB
QEMU VM this will never fail as long as the LibOS heap can service an 8 MiB
contiguous `malloc` (requiring 2,048 contiguous virtual pages, which is easily
achievable).

### WAD data

The WAD file is **not** loaded into the zone allocator. `W_Init()` memory-maps
lumps from the WAD using `fread` into zone-allocated buffers on demand. With the
memory-mapped WAD reader (Sprint 7, SCRUM-75), `fread` becomes a `memcpy` from
the in-memory module — zero additional physical memory needed for WAD storage.

### Screen buffer

`DG_ScreenBuffer` is a 640×400 RGBA8888 buffer (1,024,000 bytes, ~1 MiB)
allocated by `doomgeneric_Create()` via a direct `malloc`. This is separate from
the zone. `DG_DrawFrame` reads from this buffer and blits to the framebuffer on
every frame.

---

## 10. Design decisions and gotchas

**Why a bump allocator before a page allocator?** The page allocator's bitmap
needs somewhere to live before the page allocator exists — a classic
chicken-and-egg problem. The bump allocator breaks the cycle by providing a
one-way, no-overhead allocation primitive that works with no data structures at
all.

**Why always 4K-align bump allocations?** Two reasons: the hardware requires
page tables and the page directory to be 4K-aligned anyway, and it means the
bump allocator's output slots neatly into the PMM's page-granularity model.
Wasting a few bytes per allocation is irrelevant at boot time.

**Why does `memory_init` guard against being called twice?** `kmalloc` calls
`memory_init()` defensively if `placement_address == 0`. The explicit check
prevents a second call from resetting the pointer and clobbering
already-allocated memory if something calls `kmalloc` before `kernel_main` gets
to `memory_init()`.

**The SCRUM-135 / paging issue.** The page fault handler (vector 14) requires
an `error_stub` (pops error code before `iretq`). That `error_stub` must exist
before paging refinement begins (the current 4 GB identity map from boot works
but enforces no permissions). SCRUM-135 must be closed before Sprint 2 paging
refinement.

**WAD reservation timing.** SCRUM-8 (reserve kernel + WAD pages in PMM) must
complete before SCRUM-7 (bitmap page allocator) ships, or the allocator could
hand out pages that overlap the WAD module. In practice both are in-flight
together; the WAD reservation is part of `page_alloc_init()` and the two stories should
be merged or sequenced carefully in review.

**64-bit base/length in mmap entries.** The Multiboot 2 mmap uses `uint64_t` for
`base` and `length`. On x86_64, the kernel can address the full 64-bit physical
space, so no regions need to be skipped due to addressing limitations. However,
the current 4 GB identity map only covers the low 4 GB — regions above this
would need additional page table entries to be accessible. SCRUM-158 lifted
`page_alloc_init()`'s "first region only" limit (below), so the allocator now
registers every `MULTIBOOT_MMAP_AVAILABLE` region above 1 MB, but a region
that mmap reports above 4 GB still isn't safely usable until the identity map
is extended to reach it — that's a separate, still-open gap this ticket does
not close.

**Page allocator: every usable region, not just the first (SCRUM-158).**
`page_alloc_init()` used to `return` after registering the first qualifying
`MULTIBOOT_MMAP_AVAILABLE` region, so a second discontiguous usable block —
below the 4 GB ceiling above — went entirely unmanaged. It now loops over
every such region (up to `MAX_PAGE_REGIONS`, `src/page_alloc.c`), giving each
its own bitmap and owner table; `alloc_page_owned`/`free_page_owned`/
`page_owner`/the SCRUM-156 revocation API all resolve an address to its
owning region first. The one behavioral change this brings: `alloc_pages_contig_owned()`'s
"contiguous" only ever means "within one region" — a run can never be
satisfied by straddling a region boundary, since two mmap regions are
physically separate RAM.

**`serial_flush()` before `qemu_exit()`.** In testing mode, `kernel_main` calls
`serial_flush()` before `qemu_exit()`. This is important: QEMU's
`isa-debug-exit` device triggers an immediate VM shutdown, and any bytes still
in the UART FIFO will be lost. Always flush before exiting if serial output
needs to be captured by CI.
