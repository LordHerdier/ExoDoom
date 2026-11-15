/*
 * ramdisk.c — see ramdisk.h.
 */

#include "ramdisk.h"

#include "string.h"
#include "vmm.h"

#include <stddef.h>

#define RAMDISK_SECTOR_SIZE 512u

/* blkdev_t counts sectors in a uint32_t. */
#define RAMDISK_MAX_SECTORS 0xFFFFFFFFull

/* blkdev_t's bounds are the caller's job (blkdev.h), so the ops only move data. */
static int ramdisk_read(void *ctx, uint32_t lba, uint8_t *buf, uint32_t count)
{
    memcpy(buf, (const uint8_t *)ctx + (uint64_t)lba * RAMDISK_SECTOR_SIZE,
           (size_t)count * RAMDISK_SECTOR_SIZE);
    return BLKDEV_OK;
}

static int ramdisk_write(void *ctx, uint32_t lba, const uint8_t *buf,
                         uint32_t count)
{
    memcpy((uint8_t *)ctx + (uint64_t)lba * RAMDISK_SECTOR_SIZE, buf,
           (size_t)count * RAMDISK_SECTOR_SIZE);
    return BLKDEV_OK;
}

int ramdisk_find_module(const struct mb2_info *mb, uint64_t *start,
                        uint64_t *end)
{
    const struct mb2_tag *tag = mb2_first_tag(mb);
    const uintptr_t tags_end = (uintptr_t)mb + mb->total_size;

    while ((uintptr_t)tag < tags_end && tag->type != MB2_TAG_END) {
        if (tag->type == MB2_TAG_MODULE) {
            const struct mb2_tag_module *m = (const struct mb2_tag_module *)tag;
            const char *cmdline = (const char *)(m + 1);
            if (strcmp(cmdline, RAMDISK_MODULE_TAG) == 0) {
                *start = m->mod_start;
                *end   = m->mod_end;
                return RAMDISK_OK;
            }
        }
        tag = mb2_next_tag(tag);
    }
    return RAMDISK_ENODEV;
}

int ramdisk_make_blkdev(void *base, uint64_t bytes, blkdev_t *out)
{
    uint64_t sectors = bytes / RAMDISK_SECTOR_SIZE;

    if (base == NULL || sectors == 0 || sectors > RAMDISK_MAX_SECTORS) {
        return RAMDISK_EINVAL;
    }

    out->sectors = (uint32_t)sectors;
    out->read    = ramdisk_read;
    out->write   = ramdisk_write;
    out->ctx     = base;
    return RAMDISK_OK;
}

int ramdisk_attach(void *base, uint64_t bytes)
{
    blkdev_t dev;
    int rc = ramdisk_make_blkdev(base, bytes, &dev);
    if (rc != RAMDISK_OK) {
        return rc;
    }
    return blkdev_register_system(&dev) == (int)BLKDEV_SYSTEM ? RAMDISK_OK
                                                              : RAMDISK_EBUSY;
}

int ramdisk_init(const struct mb2_info *mb)
{
    uint64_t start, end;
    int rc = ramdisk_find_module(mb, &start, &end);
    if (rc != RAMDISK_OK) {
        return rc;
    }
    if (blkdev_get(BLKDEV_SYSTEM) != NULL) {
        return RAMDISK_EBUSY;
    }
    if (end <= start) {
        return RAMDISK_EINVAL;
    }

    /* Usable RAM is identity-mapped by vmm_init(), but only as far as the
     * memory map it was given. Refuse here rather than fault on the first read
     * from ring 3's first disk syscall. */
    uint64_t phys, flags;
    if (vmm_translate(start, &phys, &flags) != VMM_OK ||
        vmm_translate(end - 1, &phys, &flags) != VMM_OK) {
        return RAMDISK_EINVAL;
    }

    return ramdisk_attach((void *)(uintptr_t)start, end - start);
}
