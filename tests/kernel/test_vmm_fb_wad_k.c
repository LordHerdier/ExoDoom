/*
 * test_vmm_fb_wad_k.c — SCRUM-16: the framebuffer aperture reachable
 * through the paged kernel map.
 *
 * Mapped by vmm_init() before run_tests() is ever called, since it sits in
 * the MMIO hole no mmap region covers -- this test is the proof, not the
 * mechanism.
 *
 * This file used to carry a second test, proving the GRUB multiboot WAD
 * module was identity-mapped and its magic bytes readable straight through
 * that mapping. SCRUM-190 retired the module -- the IWAD now arrives via
 * ExoFS/ATA instead (src/doom_wad_disk.h) -- so there is no longer a module
 * for that test to find; coverage for the disk-backed path lives in
 * tests/kernel/test_doom_wad_disk_k.c instead.
 */

#include "kunit.h"
#include "vmm.h"
#include "mmap.h"
#include "multiboot2.h"
#include "msr.h"

#include <stdint.h>

static void test_framebuffer_aperture_is_mapped(void)
{
    const struct mb2_info *mb = mmap_get_info();
    CU_ASSERT_PTR_NOT_NULL(mb);
    if (mb == NULL) return;

    const struct mb2_tag *tag = mb2_find_tag(mb, MB2_TAG_FRAMEBUFFER);
    CU_ASSERT_PTR_NOT_NULL(tag);
    if (tag == NULL) return;

    const struct mb2_tag_framebuffer *fb =
        (const struct mb2_tag_framebuffer *)tag;
    CU_ASSERT_TRUE(fb->addr != 0);
    if (fb->addr == 0) return;

    uint64_t paddr = 0, flags = 0;
    CU_ASSERT_EQUAL(vmm_translate(fb->addr, &paddr, &flags), VMM_OK);
    CU_ASSERT_EQUAL(paddr, fb->addr);
    CU_ASSERT_TRUE((flags & VMM_PRESENT) != 0);

    /* The whole aperture, not just its first byte -- the last byte of the
     * last row is the one a real blit would actually reach. */
    uint64_t last_byte = fb->addr + (uint64_t)fb->pitch * fb->height - 1;
    CU_ASSERT_EQUAL(vmm_translate(last_byte, &paddr, NULL), VMM_OK);
    CU_ASSERT_EQUAL(paddr, last_byte);
}

/*
 * The aperture is write-combining: PAT entry 1 holds WC, and every page of the
 * aperture selects it (PWT without PCD; the PAT bit clear at either page
 * size). Without it a laptop's firmware MTRRs leave the screen uncached, and
 * the compositor's copy ran long enough with interrupts off to halve Doom's
 * speed.
 */
static void test_framebuffer_is_write_combining(void)
{
    CU_ASSERT_EQUAL((rdmsr(MSR_IA32_PAT) >> 8) & 0xFF, VMM_PAT_ENTRY1_WC);
    /* Entries 2 and 3, which PCD selects for MMIO, keep their UC types. */
    CU_ASSERT_EQUAL((rdmsr(MSR_IA32_PAT) >> 16) & 0xFF, 0x07);   /* UC- */
    CU_ASSERT_EQUAL((rdmsr(MSR_IA32_PAT) >> 24) & 0xFF, 0x00);   /* UC  */

    const struct mb2_info *mb = mmap_get_info();
    const struct mb2_tag *tag = mb != NULL ? mb2_find_tag(mb, MB2_TAG_FRAMEBUFFER) : NULL;
    CU_ASSERT_PTR_NOT_NULL(tag);
    if (tag == NULL) return;
    const struct mb2_tag_framebuffer *fb = (const struct mb2_tag_framebuffer *)tag;

    uint64_t size = (uint64_t)fb->pitch * fb->height;
    uint32_t unmapped = 0, not_wc = 0, high_pat = 0;
    for (uint64_t off = 0; off < size; off += VMM_PAGE_SIZE) {
        uint64_t flags = 0;
        if (vmm_translate(fb->addr + off, NULL, &flags) != VMM_OK) {
            unmapped++;
            continue;
        }
        if ((flags & (VMM_PWT | VMM_PCD)) != VMM_WC) {
            not_wc++;
        }
        /* The PAT bit sits at bit 7 of a 4 KiB leaf. A 2 MB leaf keeps PS
         * there instead, and vmm_translate() does not report its bit 12. */
        if (!(flags & VMM_HUGE) && (flags & VMM_PAT_4K)) {
            high_pat++;
        }
    }
    CU_ASSERT_EQUAL(unmapped, 0);
    CU_ASSERT_EQUAL(not_wc, 0);
    CU_ASSERT_EQUAL(high_pat, 0);
}

void suite_vmm_fb_wad_tests(CU_pSuite s)
{
    CU_add_test(s, "framebuffer aperture is mapped end to end",
                test_framebuffer_aperture_is_mapped);
    CU_add_test(s, "framebuffer aperture is write-combining",
                test_framebuffer_is_write_combining);
}
