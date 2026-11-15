/*
 * test_ramdisk_k.c — the RAM-backed system disk (src/ramdisk.c).
 *
 * A test boot attaches a real IDE disk and loads no module, so nothing here
 * goes through GRUB: the module lookup walks a hand-built multiboot info, and
 * the registry half runs between blkdev_save() and blkdev_restore() so every
 * disk suite after this one sees the boot-time registrations.
 */

#include "kunit.h"
#include "ramdisk.h"
#include "blkdev.h"
#include "string.h"

#include <stdint.h>
#include <stddef.h>

/* ---- A hand-built multiboot info ---------------------------------------- */

static uint8_t mb_buf[128] __attribute__((aligned(8)));

static uint8_t *mb_add_module(uint8_t *p, uint32_t start, uint32_t end,
                              const char *cmdline)
{
    struct mb2_tag_module *m = (struct mb2_tag_module *)p;
    size_t len = strlen(cmdline) + 1;

    m->type      = MB2_TAG_MODULE;
    m->size      = (uint32_t)(sizeof(*m) + len);
    m->mod_start = start;
    m->mod_end   = end;
    memcpy(m + 1, cmdline, len);
    return p + ((m->size + 7u) & ~7u);
}

static const struct mb2_info *mb_finish(uint8_t *p)
{
    struct mb2_tag *end = (struct mb2_tag *)p;
    end->type = MB2_TAG_END;
    end->size = 8;

    struct mb2_info *mb = (struct mb2_info *)mb_buf;
    mb->total_size = (uint32_t)((p + 8) - mb_buf);
    mb->reserved   = 0;
    return mb;
}

static uint8_t *mb_start(void)
{
    memset(mb_buf, 0, sizeof(mb_buf));
    return mb_buf + sizeof(struct mb2_info);
}

static void test_find_no_modules(void)
{
    uint64_t start = 0, end = 0;
    const struct mb2_info *mb = mb_finish(mb_start());

    CU_ASSERT_EQUAL(ramdisk_find_module(mb, &start, &end), RAMDISK_ENODEV);
}

static void test_find_ignores_other_modules(void)
{
    uint64_t start = 0, end = 0;
    uint8_t *p = mb_start();
    p = mb_add_module(p, 0x1000, 0x2000, "freedoom2.wad");
    p = mb_add_module(p, 0x3000, 0x4000, "");

    CU_ASSERT_EQUAL(ramdisk_find_module(mb_finish(p), &start, &end),
                    RAMDISK_ENODEV);
}

static void test_find_tagged_module_not_first(void)
{
    uint64_t start = 0, end = 0;
    uint8_t *p = mb_start();
    p = mb_add_module(p, 0x1000, 0x2000, "something else");
    p = mb_add_module(p, 0x3000, 0x5000, RAMDISK_MODULE_TAG);

    CU_ASSERT_EQUAL(ramdisk_find_module(mb_finish(p), &start, &end), RAMDISK_OK);
    CU_ASSERT_EQUAL(start, 0x3000);
    CU_ASSERT_EQUAL(end, 0x5000);
}

/* ---- The device --------------------------------------------------------- */

#define DISK_SECTORS 4u

static uint8_t disk[DISK_SECTORS * 512u];

static void test_make_counts_whole_sectors(void)
{
    blkdev_t dev;

    CU_ASSERT_EQUAL(ramdisk_make_blkdev(disk, sizeof(disk), &dev), RAMDISK_OK);
    CU_ASSERT_EQUAL(dev.sectors, DISK_SECTORS);

    CU_ASSERT_EQUAL(ramdisk_make_blkdev(disk, 512u + 100u, &dev), RAMDISK_OK);
    CU_ASSERT_EQUAL(dev.sectors, 1u);
}

static void test_make_rejects_bad_sizes(void)
{
    blkdev_t dev;

    CU_ASSERT_EQUAL(ramdisk_make_blkdev(NULL, sizeof(disk), &dev), RAMDISK_EINVAL);
    CU_ASSERT_EQUAL(ramdisk_make_blkdev(disk, 0, &dev), RAMDISK_EINVAL);
    CU_ASSERT_EQUAL(ramdisk_make_blkdev(disk, 511, &dev), RAMDISK_EINVAL);
    /* One sector past what blkdev_t's uint32_t count can name. */
    CU_ASSERT_EQUAL(ramdisk_make_blkdev(disk, (0xFFFFFFFFull + 1) * 512u, &dev),
                    RAMDISK_EINVAL);
}

/* The transfer lands at lba * 512 and touches nothing on either side. */
static void test_read_write_at_the_right_offset(void)
{
    blkdev_t dev;
    static uint8_t buf[512];

    memset(disk, 0xAA, sizeof(disk));
    CU_ASSERT_EQUAL(ramdisk_make_blkdev(disk, sizeof(disk), &dev), RAMDISK_OK);

    memset(buf, 0x5C, sizeof(buf));
    CU_ASSERT_EQUAL(dev.write(dev.ctx, 2, buf, 1), BLKDEV_OK);
    CU_ASSERT_EQUAL(disk[2u * 512u - 1u], 0xAA);
    CU_ASSERT_EQUAL(disk[2u * 512u], 0x5C);
    CU_ASSERT_EQUAL(disk[3u * 512u - 1u], 0x5C);
    CU_ASSERT_EQUAL(disk[3u * 512u], 0xAA);

    memset(buf, 0, sizeof(buf));
    CU_ASSERT_EQUAL(dev.read(dev.ctx, 2, buf, 1), BLKDEV_OK);
    CU_ASSERT_EQUAL(buf[0], 0x5C);
    CU_ASSERT_EQUAL(buf[511], 0x5C);
    CU_ASSERT_EQUAL(dev.read(dev.ctx, 1, buf, 1), BLKDEV_OK);
    CU_ASSERT_EQUAL(buf[0], 0xAA);
}

/* ---- The registry ------------------------------------------------------- */

static void test_attach_fills_the_system_slot(void)
{
    blkdev_snapshot_t saved;

    blkdev_save(&saved);
    blkdev_unregister(BLKDEV_SYSTEM);

    CU_ASSERT_EQUAL(ramdisk_attach(disk, sizeof(disk)), RAMDISK_OK);
    const blkdev_t *dev = blkdev_get(BLKDEV_SYSTEM);
    CU_ASSERT_PTR_NOT_NULL(dev);
    if (dev != NULL) {
        CU_ASSERT_EQUAL(dev->sectors, DISK_SECTORS);
        CU_ASSERT_TRUE(dev->ctx == disk);
    }

    blkdev_restore(&saved);
}

static void test_attach_never_replaces_a_system_disk(void)
{
    blkdev_snapshot_t saved;
    static uint8_t other[512];

    blkdev_save(&saved);
    blkdev_unregister(BLKDEV_SYSTEM);

    CU_ASSERT_EQUAL(ramdisk_attach(other, sizeof(other)), RAMDISK_OK);
    CU_ASSERT_EQUAL(ramdisk_attach(disk, sizeof(disk)), RAMDISK_EBUSY);
    CU_ASSERT_TRUE(blkdev_get(BLKDEV_SYSTEM)->ctx == other);

    blkdev_restore(&saved);
}

/* The acceptance rule behind "a real system disk wins", on the boot path's own
 * entry point: the module is there and valid, and the registered disk stays. */
static void test_init_leaves_a_real_disk_alone(void)
{
    blkdev_snapshot_t saved;
    static uint8_t real[512];
    blkdev_t real_dev;

    blkdev_save(&saved);
    blkdev_unregister(BLKDEV_SYSTEM);
    CU_ASSERT_EQUAL(ramdisk_make_blkdev(real, sizeof(real), &real_dev), RAMDISK_OK);
    CU_ASSERT_EQUAL(blkdev_register_system(&real_dev), (int)BLKDEV_SYSTEM);

    uint8_t *p = mb_add_module(mb_start(), 0x3000, 0x5000, RAMDISK_MODULE_TAG);
    CU_ASSERT_EQUAL(ramdisk_init(mb_finish(p)), RAMDISK_EBUSY);
    CU_ASSERT_TRUE(blkdev_get(BLKDEV_SYSTEM)->ctx == real);

    blkdev_restore(&saved);
}

static void test_init_without_a_module_registers_nothing(void)
{
    blkdev_snapshot_t saved;

    blkdev_save(&saved);
    blkdev_unregister(BLKDEV_SYSTEM);

    CU_ASSERT_EQUAL(ramdisk_init(mb_finish(mb_start())), RAMDISK_ENODEV);
    CU_ASSERT_PTR_NULL(blkdev_get(BLKDEV_SYSTEM));

    blkdev_restore(&saved);
}

void suite_ramdisk_tests(CU_pSuite s)
{
    CU_add_test(s, "find: no modules", test_find_no_modules);
    CU_add_test(s, "find: ignores other modules", test_find_ignores_other_modules);
    CU_add_test(s, "find: tagged module need not be first",
                test_find_tagged_module_not_first);
    CU_add_test(s, "make: counts whole sectors", test_make_counts_whole_sectors);
    CU_add_test(s, "make: rejects bad sizes", test_make_rejects_bad_sizes);
    CU_add_test(s, "ops: transfer lands at the right offset",
                test_read_write_at_the_right_offset);
    CU_add_test(s, "attach: fills the system slot",
                test_attach_fills_the_system_slot);
    CU_add_test(s, "attach: never replaces a system disk",
                test_attach_never_replaces_a_system_disk);
    CU_add_test(s, "init: leaves a real disk alone",
                test_init_leaves_a_real_disk_alone);
    CU_add_test(s, "init: no module registers nothing",
                test_init_without_a_module_registers_nothing);
}
