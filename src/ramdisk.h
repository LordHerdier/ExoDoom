#pragma once

#include <stdint.h>

#include "blkdev.h"
#include "multiboot2.h"

/*
 * ramdisk.h — a system disk held in RAM, for machines the kernel has no disk
 * driver for.
 *
 * A laptop has NVMe and USB 3, and this kernel drives legacy IDE and UHCI, so
 * once GRUB has handed over there is no device left that can read the stick it
 * booted from. GRUB itself can read it, through firmware services, so
 * src/grub-usb.cfg has it load build/exodoom_disk.img as a multiboot module and
 * this file registers those bytes as the system disk. Everything above
 * blkdev_get() -- exo_disk_*, ExoFS, the shell, Doom's WAD -- is unchanged.
 *
 * WRITES LAST UNTIL REBOOT. They land in the module's memory and nothing puts
 * them back on the stick, so savegames and installed programs are lost at
 * power-off.
 *
 * A REAL SYSTEM DISK WINS. ramdisk_init() only fills slot BLKDEV_SYSTEM if
 * src/ata.c left it empty, so a module can never hide a disk that would have
 * kept its writes.
 *
 * The module is found by its command line rather than by being the first one,
 * so nothing else that loads a module can be mistaken for a disk image.
 */

#define RAMDISK_MODULE_TAG "exodisk"

#define RAMDISK_OK       0
#define RAMDISK_ENODEV (-1)  /* no module carries RAMDISK_MODULE_TAG          */
#define RAMDISK_EINVAL (-2)  /* under one sector, too large, or not mapped    */
#define RAMDISK_EBUSY  (-3)  /* the system slot already holds a real disk     */

/* Find the module whose command line is RAMDISK_MODULE_TAG. */
int ramdisk_find_module(const struct mb2_info *mb, uint64_t *start,
                        uint64_t *end);

/* Fill `out` with a device over [base, base + bytes). A partial trailing sector
 * is left out. */
int ramdisk_make_blkdev(void *base, uint64_t bytes, blkdev_t *out);

/* Register [base, base + bytes) as the system disk. */
int ramdisk_attach(void *base, uint64_t bytes);

/* The boot-time entry point: find the module and attach it. Call after every
 * driver that registers a system disk, and before syscall_disk_init(). */
int ramdisk_init(const struct mb2_info *mb);
