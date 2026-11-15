#!/usr/bin/env bash
set -euo pipefail

cd /work

# shellcheck source=parallel.sh
source "$(dirname "${BASH_SOURCE[0]}")/parallel.sh"

mkdir -p build/isodir/boot/grub
cp /usr/share/grub/unicode.pf2 build/isodir/boot/grub/

echo "[1/7] Fetch freedoom2 IWAD"
# Fetched at build time and pinned by sha1 rather than committed (SCRUM-164)
# -- avoids a 29 MB binary in git and makes swapping WADs a URL+hash edit
# here. build/ is bind-mounted from the host (see Makefile), so a valid
# download is reused across builds instead of re-fetched every time.
#
# Official Freedoom v0.13.0 release (github.com/freedoom/freedoom).
# ZIP_SHA256 was checked against the project's GPG-signed
# freedoom-0.13.0-CHECKSUM before pinning; WAD_SHA1 is freedoom2.wad's own
# hash once extracted from that verified zip. Re-verify both if this pin
# ever changes.
ZIP_URL="https://github.com/freedoom/freedoom/releases/download/v0.13.0/freedoom-0.13.0.zip"
ZIP_SHA256="3f9b264f3e3ce503b4fb7f6bdcb1f419d93c7b546f4df3e874dd878db9688f59"
WAD_SHA1="975f781e6d801c0a23e3caa33f70493efe68a880"
WAD_PATH="build/freedoom2.wad"
ZIP_PATH="build/freedoom-0.13.0.zip"

mkdir -p build
if [[ -f "$WAD_PATH" ]] && echo "${WAD_SHA1}  ${WAD_PATH}" | sha1sum -c - >/dev/null 2>&1; then
  echo "    cached at $WAD_PATH, sha1 verified"
else
  echo "    downloading freedoom-0.13.0.zip..."
  curl -fsSL "$ZIP_URL" -o "$ZIP_PATH"
  if ! echo "${ZIP_SHA256}  ${ZIP_PATH}" | sha256sum -c -; then
    echo "    ERROR: freedoom-0.13.0.zip sha256 mismatch"
    rm -f "$ZIP_PATH"
    exit 1
  fi
  unzip -p "$ZIP_PATH" "freedoom-0.13.0/freedoom2.wad" > "$WAD_PATH"
  rm -f "$ZIP_PATH"
  if ! echo "${WAD_SHA1}  ${WAD_PATH}" | sha1sum -c -; then
    echo "    ERROR: freedoom2.wad sha1 mismatch"
    echo "           got:  $(sha1sum "$WAD_PATH" | awk '{print $1}')"
    echo "           want: ${WAD_SHA1}"
    rm -f "$WAD_PATH"
    exit 1
  fi
  echo "    downloaded and verified"
fi

# -- The IWAD filename is spelled in two places; assert they agree --------
#
# LIBOS_WAD_FILE_NAME (src/libos_wad_params.h) is the one #define
# src/doomgeneric_exo.c's DOOM_IWAD_NAME and src/syscall_launch.c's
# ExoFS open both now source their copy of this name from (SCRUM-190) --
# see that header's own comment for the three places that have to agree.
# Before SCRUM-190 a third spelling (src/grub.cfg's module2 line) had to
# agree too; now that the WAD arrives via the disk image built below
# instead of a multiboot module, the image builder is handed $wad_file
# directly (see step [1b/7]) rather than carrying a third hardcoded copy of
# the name. Review feedback on PR #101 called the old three-way drift out
# as a real fragility; keeping this check costs two lines and turns a "Game
# mode indeterminate. No IWAD file was found" runtime failure into a build
# error.
wad_file="$(basename "$WAD_PATH")"
blob_name="$(sed -n 's/^#define LIBOS_WAD_FILE_NAME "\(.*\)"$/\1/p' \
             src/libos_wad_params.h)"

if [[ -z "$blob_name" ]]; then
  echo "    ERROR: could not read LIBOS_WAD_FILE_NAME from src/libos_wad_params.h"
  exit 1
fi
if [[ "$wad_file" != "$blob_name" ]]; then
  echo "    ERROR: IWAD filename disagreement --"
  echo "             downloaded by this script  : $wad_file"
  echo "             LIBOS_WAD_FILE_NAME         : $blob_name"
  echo "           Both must match, or Doom's D_FindIWAD() will not find the"
  echo "           WAD the disk image carries."
  exit 1
fi
echo "    IWAD name agrees across build.sh and LIBOS_WAD_FILE_NAME ($wad_file)"

echo "[1b/7] Build ExoFS-formatted disk image (SCRUM-190)"
# Replaces the old GRUB multiboot2 module: freedoom2.wad now lives in a real
# ExoFS volume on build/exodoom_disk.img, read back through
# exo_disk_read/exo_disk_write + src/libos_fs/ at launch time
# (src/syscall_launch.c, src/doom_wad_disk.c) instead of being mapped in by
# GRUB before the kernel ever runs. tools/mkexofsimg links the real ExoFS
# sources against a host-side block-device shim
# (tools/mkexofsimg/host_blockdev.c) -- see that tool's own header comment
# for why it is a legitimate independent implementation of
# exofs_blockdev.h's seam, not a format reimplemented by hand.
#
# This one image is now attached to every QEMU invocation (see Makefile),
# test and normal boot alike -- src/ata.c only ever speaks to one drive, so
# there is exactly one image to share. wad_base_lba (read from
# src/doom_wad_disk.h, the same #define src/doom_wad_disk.c mounts at) is
# past every LBA the pre-existing raw-sector/ExoFS KUnit fixtures already
# reserve on the image this one replaces, build/ata_scratch.img -- see that
# header's own comment for the exact layout. SCRUM-237 (per-program
# filesystem isolation) reuses the same mechanism with a different
# base_lba per program.
wad_base_lba="$(sed -n 's/^#define LIBOS_WAD_DISK_BASE_LBA \([0-9]*\)u\?$/\1/p' \
                src/doom_wad_disk.h)"
if [[ -z "$wad_base_lba" ]]; then
  echo "    ERROR: could not read LIBOS_WAD_DISK_BASE_LBA from src/doom_wad_disk.h"
  exit 1
fi
#
# Native gcc (gcc + libc6-dev, Dockerfile.build's runtime image -- distinct
# from the builder stage's build-essential, which only exists to compile
# the x86_64-elf cross toolchain and is discarded), not x86_64-elf-gcc: this
# runs on the build host, not on the target kernel. Deliberately NOT passed
# "-I src" when compiling tools/mkexofsimg/*.c -- see those files' own
# comments for why that would shadow their real <stdio.h>/<stdlib.h> with
# the project's freestanding shims.
mkdir -p build/mkexofsimg_obj
gcc -std=c99 -O2 -Wall -Wextra -Werror \
  -I src/libos_fs -c tools/mkexofsimg/main.c \
  -o build/mkexofsimg_obj/main.o
gcc -std=c99 -O2 -Wall -Wextra -Werror \
  -I src/libos_fs -c tools/mkexofsimg/host_blockdev.c \
  -o build/mkexofsimg_obj/host_blockdev.o
gcc -std=c99 -O2 -Wall -Wextra -Werror \
  -c tools/mkexofsimg/host_libos_heap.c \
  -o build/mkexofsimg_obj/host_libos_heap.o
for f in exofs_volume exofs_fat exofs_dir exofs_dirent exofs_name exofs_path \
         exofs_file; do
  gcc -std=c99 -O2 -Wall -Wextra -Werror \
    -I src -c "src/libos_fs/$f.c" -o "build/mkexofsimg_obj/$f.o"
done
gcc -o build/mkexofsimg build/mkexofsimg_obj/*.o

# The image itself is written by step [2e2/7], after the ring-3 targets exist:
# it now carries program packages (SCRUM-230) alongside the IWAD, and a package
# is built from a target's code/data blobs.

if [[ "${DEBUG:-0}" == "1" ]]; then
  CFLAGS=(-std=gnu99 -ffreestanding -g -O0 -Wall -Wextra -mno-red-zone -mcmodel=small -mno-sse -mno-sse2 -mno-mmx)
else
  CFLAGS=(-std=gnu99 -ffreestanding -O2 -Wall -Wextra -mno-red-zone -mcmodel=small -mno-sse -mno-sse2 -mno-mmx)
fi

if [[ "${TESTING:-0}" == "1" ]]; then
  CFLAGS+=(-DTESTING)
fi

# AUDIO_PROFILE=1: the MUSPROF/HDAPROF serial reports (docs/drivers/hda.md
# §12.12).  In CFLAGS, so it reaches the kernel and the ring-3 libos_doom
# target (probe_cflags below is derived from this array) alike.
if [[ "${AUDIO_PROFILE:-0}" == "1" ]]; then
  CFLAGS+=(-DAUDIO_PROFILE)
fi

LDFLAGS=(-T src/linker.ld -ffreestanding -O2 -nostdlib -z max-page-size=0x1000)

echo "[2/7] Assemble boot.s"
# RING3_PROBE makes boot.s set the U/S bit through the identity map, without
# which the ring-3 syscall test (tests/kernel/ring3_probe.s) cannot execute a
# single instruction.  It is scoped to test builds on purpose: it opens all of
# physical memory to ring 3, which is exactly what SCRUM-48 and SCRUM-55/-56
# exist to close.  A shipped kernel keeps supervisor-only pages.
BOOT_ASFLAGS=()
if [[ "${TESTING:-0}" == "1" ]]; then
  BOOT_ASFLAGS+=(--defsym RING3_PROBE=1)
fi

x86_64-elf-as "${BOOT_ASFLAGS[@]}" src/boot.s -o build/boot.o

echo "[2b/7] Verify page-table protection"
# Assert the U/S gate landed the way this build intends, rather than trusting
# that it did.  boot.s exports the two flag words it actually used as absolute
# symbols, so this reads the real constants -- not a restatement of them that
# could drift, and not instruction encodings that could change.
#
# Both directions are worth checking:
#   - a shipped kernel with U/S set would expose all kernel memory to ring 3;
#   - a test kernel *without* it triple-faults the moment the ring-3 probe is
#     entered, which surfaces as an unexplained CI timeout rather than a
#     failing assertion.
# Read one absolute symbol's value out of an object/ELF via nm -- reused
# below (step 3b) to read libos_c_probe.elf's __libos_c_probe_bss_start/_end,
# the same "trust the real exported constant, not a restatement of it"
# reasoning as here.
nm_symbol_value() {
  x86_64-elf-nm "$1" | awk -v s="$2" '$3 == s { print $1 }'
}

pt_link="$(nm_symbol_value build/boot.o boot_pt_link_flags)"
pt_leaf="$(nm_symbol_value build/boot.o boot_pt_leaf_flags)"

if [[ -z "$pt_link" || -z "$pt_leaf" ]]; then
  echo "    ERROR: boot.s no longer exports boot_pt_link_flags/boot_pt_leaf_flags."
  echo "           These guard the ring-3 U/S gate -- restore them, do not"
  echo "           delete this check.  See docs/memory.md."
  exit 1
fi

if [[ "${TESTING:-0}" == "1" ]]; then
  want_link=0000000000000007; want_leaf=0000000000000087
  want_desc="user-accessible (ring-3 probe)"
else
  want_link=0000000000000003; want_leaf=0000000000000083
  want_desc="supervisor-only"
fi

if [[ "$pt_link" != "$want_link" || "$pt_leaf" != "$want_leaf" ]]; then
  echo "    ERROR: identity map has the wrong protection for this build."
  echo "           expected ($want_desc): link=0x${want_link: -2} leaf=0x${want_leaf: -2}"
  echo "           got:                     link=0x${pt_link: -2} leaf=0x${pt_leaf: -2}"
  if [[ "${TESTING:-0}" != "1" ]]; then
    echo
    echo "           A shipped kernel must NOT set the U/S bit: it would make"
    echo "           all 4 GB of the identity map readable and writable from"
    echo "           ring 3, including kernel text and the page tables."
    echo "           RING3_PROBE belongs to TESTING=1 builds only."
  fi
  exit 1
fi

echo "    identity map is $want_desc (link=0x${pt_link: -2} leaf=0x${pt_leaf: -2})"

objs=(build/boot.o)

probe_cflags=("${CFLAGS[@]/-mcmodel=small/-mcmodel=large}" -fno-toplevel-reorder)

# -fno-toplevel-reorder: libos_build_image() always treats byte 0 of the
# code blob as the entry point -- no ELF symbol lookup, no e_entry, just the
# base address (see its own comment in src/libos_launch.h and
# build_ring3_link_target's $4 doc below). ld places each *object file's*
# .text contiguously in command-line order, but WITHIN one object, GCC's
# default -ftoplevel-reorder (on by default from -O1 up) is free to emit
# top-level definitions -- static functions included -- in any order it
# finds convenient for code locality, regardless of source order. Discovered
# the hard way building the SCRUM-110 shell target: a second, small static
# helper compiled to a standalone function (not inlined, since it had two
# call sites) ended up placed by GCC *before* shell_main() in the object's
# .text, even with shell_main() written first in the source -- so the
# launched context executed that helper's bytes as its entry and immediately
# page-faulted on an early write into the (non-writable) code region.
# -fno-toplevel-reorder is the actual, verified fix (confirmed via
# `x86_64-elf-nm -n` on the linked .elf showing the entry function's symbol
# at the lowest address after adding this flag) -- an earlier attempt with
# -fno-reorder-functions alone did NOT fix it, since that flag governs a
# different, profile-guided hot/cold partitioning pass, not this one.
# libos_c_probe.c and libc_shim_probe.c never hit this because each keeps
# its entry function as the ONLY function in its own object; this flag lifts
# that as a hard requirement for every ring-3 link target instead of relying
# on each new one to rediscover it independently.

# Compile+link one ring-3 link target at its real, final ring-3 addresses
# (LIBOS_LAUNCH_CODE_VADDR/_DATA_VADDR) rather than copied there afterward
# like the hand-written .s probes, and objcopy its .text/.data into blobs
# embedded in the kernel image -- the shape libos_c_probe.c's own comment
# describes, shared here so libos_c_probe (SCRUM-173) and libc_shim_probe
# (SCRUM-51) -- and whatever the next such target turns out to be -- can't
# drift on it. mcmodel=large (probe_cflags, set once above) replaces the
# kernel's own mcmodel=small: that model only supports symbols in the first
# 2 GB, and LIBOS_LAUNCH_CODE_VADDR sits inside the 64 TiB LibOS window
# (EXO_USER_VA_BASE, src/exo_syscall.h), nowhere near it.
#
# Defined here, ahead of step 3's C compile loop below, rather than after it
# as originally written: SCRUM-110's shell target (called immediately below)
# must be built and its src/shell/shell_layout.h generated *before*
# src/kernel.c compiles, since that file #includes it -- unlike
# libos_c_probe/libc_shim_probe (called further down, inside the TESTING=1
# block), which nothing in step 3 depends on.
#
#   $1        name      -- link target name; also its entry symbol
#                          (${name}_main), its bss symbols
#                          (__${name}_bss_start/_end), the _layout.h
#                          basename and the _BSS_LEN macro prefix
#                          (upper-cased), e.g. "libos_c_probe"
#   $2        dir        -- directory holding $name.c(s) and where
#                          ${name}_layout.h is generated
#   $3        extra_inc  -- extra -I path for the compile step ("" for none)
#   $4        extra_cflags -- extra/overriding compiler flags for this one
#                          target, space-separated ("" for none). Appended
#                          after probe_cflags, so a later flag wins over an
#                          earlier one -- which is how libos_doom (SCRUM-66)
#                          turns SSE back on with "-msse -msse2" despite
#                          probe_cflags inheriting the kernel's -mno-sse.
#                          Doom needs SSE and the kernel must not have it;
#                          docker/scripts/build-doom.sh's own comment has why
#                          that is an ABI requirement, not a preference.
#   $5..      srcs       -- source files to compile and link, IN ORDER: the
#                          first one lands at offset 0 of the .text blob
#                          (ld places each input file's .text contiguously
#                          in command-line order), which is what
#                          libos_build_image() treats as entry_vaddr -- so
#                          the file defining the entry point MUST be listed
#                          first whenever more than one source is passed.
# Appends the resulting code/data blob objects to the global `objs` array.
build_ring3_link_target() {
  local name="$1" dir="$2" extra_inc="$3" extra_cflags="$4"
  shift 4
  local srcs=("$@")

  local target_cflags=("${probe_cflags[@]}")
  if [[ -n "$extra_cflags" ]]; then
    # Deliberately unquoted: extra_cflags is a space-separated flag list from
    # this script's own call sites, never outside input.
    target_cflags+=($extra_cflags)
  fi

  # Compiling one source is independent of every other -- only the final
  # `x86_64-elf-ld` command line below is order-sensitive (see this
  # function's own top comment), so target_objs is built up-front, in
  # source order, and the actual `gcc -c` calls run in parallel via
  # run_parallel (docker/scripts/parallel.sh). _compile_ring3_one is a
  # closure over target_cflags/extra_inc through bash's normal dynamic
  # scoping -- run_parallel's subshells are forks of this function's own
  # shell, not separate processes, so they see it without having to
  # serialize it into the job string.
  _compile_ring3_one() {
    local c="$1" o="$2"
    echo "    CC $(basename "$c") (${name}, ring 3)"
    if [[ -n "$extra_inc" ]]; then
      x86_64-elf-gcc -c "$c" -o "$o" "${target_cflags[@]}" -I src/ -I "$extra_inc"
    else
      x86_64-elf-gcc -c "$c" -o "$o" "${target_cflags[@]}" -I src/
    fi
  }

  local target_objs=() cmds=()
  for c in "${srcs[@]}"; do
    local o="build/${name}_$(basename "${c%.c}.o")"
    target_objs+=("$o")
    cmds+=("$(qcmd _compile_ring3_one "$c" "$o")")
  done
  run_parallel "${cmds[@]}" || {
    echo "    ERROR: one or more ${name} sources failed to compile"
    exit 1
  }

  # ld's expression syntax has no C integer-suffix notion, so LIBOS_LAUNCH_*'s
  # ULL literals (src/libos_launch.h) survive cpp expansion intact and then
  # fail to parse; strip the suffix (unambiguous here -- 'U'/'L' cannot occur
  # inside a hex literal, so every "ULL" in the preprocessed output is a C
  # suffix, never a false match).
  #
  # tests/kernel/ring3_link_target.ld.in is one shared template for every
  # such target; RING3_ENTRY_SYM/_BSS_START_SYM/_BSS_END_SYM are this
  # target's own names, substituted the same way EXO_KERNEL and
  # LIBOS_LAUNCH_CODE_VADDR already are on this same cpp pass.
  x86_64-elf-gcc -E -P -x assembler-with-cpp -I src/ -DEXO_KERNEL \
    -DRING3_ENTRY_SYM="${name}_main" \
    -DRING3_BSS_START_SYM="__${name}_bss_start" \
    -DRING3_BSS_END_SYM="__${name}_bss_end" \
    tests/kernel/ring3_link_target.ld.in | sed 's/ULL//g' > "build/$name.ld"
  x86_64-elf-ld -T "build/$name.ld" -o "build/$name.elf" "${target_objs[@]}"

  x86_64-elf-objcopy -O binary --only-section=.text \
    "build/$name.elf" "build/${name}_code.bin"
  x86_64-elf-objcopy -O binary --only-section=.data \
    "build/$name.elf" "build/${name}_data.bin"

  # .bss carries no file bytes to extract -- its length comes from the
  # linker-defined start/end symbols instead, via the nm_symbol_value()
  # helper step 2b uses to read boot.s's exported flag words.
  local bss_start bss_end bss_len
  bss_start=0x$(nm_symbol_value "build/$name.elf" "__${name}_bss_start")
  bss_end=0x$(nm_symbol_value "build/$name.elf" "__${name}_bss_end")
  if [[ "$bss_start" == "0x" || "$bss_end" == "0x" ]]; then
    echo "    ERROR: $name.elf missing __${name}_bss_start/_end"
    echo "           -- did tests/kernel/ring3_link_target.ld.in's .bss block change?"
    exit 1
  fi
  bss_len=$(( bss_end - bss_start ))

  # Generated into the target's own directory, not build/: a plain
  # #include "${name}_layout.h" from the matching tests/kernel/test_*_k.c
  # (one level up) then resolves via cpp's "search the including file's own
  # directory" rule with no -I flag needed on the shared test-compile loop
  # below -- the same reasoning as keeping these sources out of that loop's
  # glob in the first place.
  local macro_prefix
  macro_prefix=$(echo "$name" | tr '[:lower:]' '[:upper:]')
  printf '#define %s_BSS_LEN %d\n' "$macro_prefix" "$bss_len" \
    > "$dir/${name}_layout.h"

  # objcopy -I binary derives symbol names from the exact path given on the
  # command line; cd into build/ first so they come out as the predictable
  # _binary_${name}_{code,data}_bin_{start,end,size} rather than something
  # that embeds this script's working directory.
  ( cd build && x86_64-elf-objcopy -I binary -O elf64-x86-64 -B i386:x86-64 \
      "${name}_code.bin" "${name}_code_blob.o" )
  ( cd build && x86_64-elf-objcopy -I binary -O elf64-x86-64 -B i386:x86-64 \
      "${name}_data.bin" "${name}_data_blob.o" )
  # A target whose program ships as a package on the disk image (SCRUM-230)
  # still gets its blobs and layout header built -- the packager reads them --
  # but is not linked into the kernel.
  if [[ "${ring3_embed:-1}" == "1" ]]; then
    objs+=("build/${name}_code_blob.o" "build/${name}_data_blob.o")
  fi
}

echo "[2c/7] Build shell LibOS (SCRUM-110)"
# Unlike libos_c_probe/libc_shim_probe (built further down, inside the
# TESTING=1 block), this target is built UNCONDITIONALLY, and ahead of step
# 3's C compile loop -- because kernel_main() launches it on every normal
# boot (src/kernel.c), not just under a test harness, and src/kernel.c
# itself #includes the generated src/shell/shell_layout.h this call
# produces. Same build_ring3_link_target mechanism otherwise:
# src/shell/shell_main.c is its own subdirectory (like src/doom/)
# specifically so step 3's plain `src/*.c` glob below never sees it -- it
# must be compiled once, without -DEXO_KERNEL, for the real ring-3 syscall
# stubs, not twice (kernel view + LibOS view) the way every ordinary
# src/*.c file is.
#
# src/fb.c and src/fb_console.c are pulled in unmodified -- both are
# already framebuffer-address-agnostic freestanding C with no EXO_KERNEL
# gate, so the same text console logic src/kernel.c's own boot banner uses
# now also runs as compiled ring-3 code against the shell's own mapped
# framebuffer. src/libos_fb.c (SCRUM-36) composes
# exo_fb_acquire()/exo_page_map() into the single libos_fb_map() call
# shell_main.c uses to get that mapping.
#
# shell_main.c MUST come first in this list -- see build_ring3_link_target's
# own comment on why source order determines entry_vaddr.
#
# SCRUM-202 adds src/libos_fs/*.c (ExoFS). Step [3b5/7] below's allowlist
# says ExoFS's *own* object files reduce to just memcpy/memset/memcmp/
# strlen/libos_heap_alloc/_free, but those aren't the only functions in the
# TUs that provide them: src/string.c also defines strcasecmp/strdup (which
# call tolower()/malloc()), and src/libos_heap.c/src/libos_page_alloc.c call
# printf() on their diagnostic paths (heap-grow failures, double frees).
# Pulling in just the three files the allowlist names left those
# undefined at link time, so this is the same full libc-shim set
# tests/kernel/libc_shim_probe/ already links (step [3b2/7] below) --
# src/stdlib.c (malloc/free/realloc -> libos_heap_alloc/_free/_realloc),
# src/stdio.c (printf -> exo_serial_write), src/string.c, src/ctype.c,
# src/errno.c, src/fpconv.c (stdio/stdlib's float support) -- plus
# src/libos_heap.c/src/libos_page_alloc.c/src/libos_fb.c. Budget is not a
# concern: LIBOS_LAUNCH_MAX_{CODE,DATA}_PAGES are 192/192 (raised for
# Doom, which alone uses ~97/~99 of them).
#
# SCRUM-263 adds src/shell/shell_help.c (help matching/formatting). It is
# also compiled into the TESTING kernel further down, for
# tests/kernel/test_shell_help_k.c. SCRUM-233 adds src/shell/shell_install.c
# (the `install` copy) the same way, for tests/kernel/test_shell_install_k.c.
# SCRUM-266 adds src/shell/shell_mount.c (the mount table and path router),
# likewise, for tests/kernel/test_shell_mount_k.c. SCRUM-271 adds
# src/shell/shell_err.c (errno wording), likewise, for test_shell_err_k.c.
# SCRUM-273 adds src/shell/shell_hist.c (command history), likewise, for
# test_shell_hist_k.c. SCRUM-274 adds src/shell/shell_complete.c (Tab
# completion matching), likewise, for test_shell_complete_k.c. SCRUM-294 adds
# src/shell/shell_layout_cfg.c (the layout manifest parser), likewise, for
# test_shell_layout_cfg_k.c; nothing in the shell calls it until `layout apply`
# (SCRUM-298), but linking it here keeps it building as ring-3 code.
# SCRUM-301 adds src/shell/shell_run_args.c (`run` argument text to launch
# params), likewise, for test_shell_run_args_k.c.
build_ring3_link_target shell src/shell "" "" \
  src/shell/shell_main.c src/shell/shell_help.c src/shell/shell_install.c \
  src/shell/shell_mount.c src/shell/shell_err.c src/shell/shell_hist.c src/shell/shell_complete.c \
  src/shell/shell_layout_cfg.c src/shell/shell_run_args.c \
  src/fb.c src/fb_console.c src/libos_fb.c \
  src/stdlib.c src/stdio.c src/string.c src/ctype.c \
  src/errno.c src/fpconv.c src/libos_heap.c src/libos_page_alloc.c \
  src/libos_fs/exofs_volume.c src/libos_fs/exofs_fat.c \
  src/libos_fs/exofs_name.c src/libos_fs/exofs_dirent.c \
  src/libos_fs/exofs_path.c src/libos_fs/exofs_dir.c \
  src/libos_fs/exofs_file.c src/libos_fs/exofs_blockdev.c

echo "[2d/7] Build WAD/flat/automap viewer LibOS (SCRUM-178)"
# Same reasoning and same mechanism as the shell step just above: built
# UNCONDITIONALLY and ahead of step 3's C compile loop, because
# src/syscall_launch.c (the kernel-side #21 handler that launches this
# LibOS from the shell's "wadview" command) #includes the generated
# src/libos_wad_viewer/libos_wad_viewer_layout.h this call produces.
# src/libos_wad_viewer/ is its own subdirectory for the same reason
# src/shell/ is: step 3's plain `src/*.c` glob below must never compile
# libos_wad_viewer.c with -DEXO_KERNEL.
#
# src/wad.c/src/flat.c/src/automap.c are the engine (WAD parsing, flat
# texture blitting, automap line rendering); src/fb.c/src/fb_console.c/
# src/libos_fb.c are the same framebuffer/text-console/mapping code the
# shell target above already links in unmodified. libos_wad_viewer.c MUST
# come first in this list --
# see build_ring3_link_target's own comment on why source order determines
# entry_vaddr (this target also carries the
# __attribute__((section(".text.entry"))) belt-and-suspenders fix its own
# top comment describes, for the same reason the shell target's comment
# gives for keeping shell_main() textually first too). The same ordering
# also fixes this target's params struct at offset 0 of .data (SCRUM-175):
# libos_wad_viewer.c's g_wad_params is that TU's first global, and being
# first in this source list is what puts it first in link order too -- see
# libos_launch_patch_params()'s comment in src/libos_launch.h.
build_ring3_link_target libos_wad_viewer src/libos_wad_viewer "" "" \
  src/libos_wad_viewer/libos_wad_viewer.c src/wad.c src/flat.c src/automap.c \
  src/fb.c src/fb_console.c src/libos_fb.c

echo "[2e/7] Build clock demo LibOS (SCRUM-168)"
# Same reasoning and same mechanism as the shell/WAD-viewer steps just
# above: built UNCONDITIONALLY and ahead of step 3's C compile loop, because
# src/syscall_launch.c (the kernel-side #22 handler that launches this
# LibOS from the shell's "clock" command) #includes the generated
# src/libos_clock/libos_clock_layout.h this call produces. src/libos_clock/
# is its own subdirectory for the same reason src/shell/ and
# src/libos_wad_viewer/ are: step 3's plain `src/*.c` glob below must never
# compile libos_clock.c with -DEXO_KERNEL.
#
# src/fb.c/src/fb_console.c/src/libos_fb.c are the same framebuffer/
# text-console/mapping code the shell and WAD-viewer targets above already
# link in unmodified. libos_clock.c MUST come first in this list -- see
# build_ring3_link_target's own comment on why source order determines
# entry_vaddr (this target also carries the
# __attribute__((section(".text.entry"))) belt-and-suspenders fix, for the
# same reason the WAD-viewer target's own comment gives).
#
# Like Snake below, the clock ships as a package (SCRUM-231): its blobs and
# layout header are built for the packager but not linked into the kernel, and
# the shell's `clock` command is `run clock.exo`.
ring3_embed=0
build_ring3_link_target libos_clock src/libos_clock "" "" \
  src/libos_clock/libos_clock.c src/fb.c src/fb_console.c src/libos_fb.c
ring3_embed=1

echo "[2e/7] Build resource dashboard LibOS (SCRUM-236)"
# Same mechanism as the clock above: a package (top.exo), blobs built
# for the packager and not linked into the kernel.
ring3_embed=0
build_ring3_link_target libos_top src/libos_top "" "" \
  src/libos_top/libos_top.c src/fb.c src/fb_console.c src/libos_fb.c
ring3_embed=1

echo "[2e/7] Build hello-world LibOS (SCRUM-238)"
# The worked example docs/libos-authoring.md walks through, packaged as
# hello.exo below so that walkthrough is built and run, not just written.
# Same shape as the clock: a package, not linked into the kernel, and
# libos_hello.c first in the list.
ring3_embed=0
build_ring3_link_target libos_hello src/libos_hello "" "" \
  src/libos_hello/libos_hello.c src/fb.c src/fb_console.c src/libos_fb.c
ring3_embed=1

echo "[2e/7] Build crash-on-purpose LibOS (SCRUM-283)"
# A program that reads address 0, packaged as crash.exo so fault containment
# can be seen on a real boot (`run crash`). Same shape as hello above.
ring3_embed=0
build_ring3_link_target libos_crash src/libos_crash "" "" \
  src/libos_crash/libos_crash.c src/fb.c src/fb_console.c src/libos_fb.c
ring3_embed=1

echo "[2f/7] Build Snake LibOS (SCRUM-182)"
# Same reasoning and same mechanism as the WAD viewer step just above: built
# UNCONDITIONALLY, with its blobs built but NOT linked into the kernel
# (SCRUM-230): the packager below reads them and the generated
# src/libos_snake/libos_snake_layout.h. src/libos_snake/
# is its own subdirectory for the same reason src/libos_wad_viewer/ is: step
# 3's plain `src/*.c` glob below must never compile libos_snake.c with
# -DEXO_KERNEL.
#
# Simpler than the WAD viewer target: no params struct, so no equivalent of
# g_wad_params's "must be the first global in the first-listed source file"
# requirement -- only entry-point placement (.text offset 0) needs
# libos_snake.c listed first, matching every other ring-3 target's
# convention (and its own __attribute__((section(".text.entry"))) belt-and-
# suspenders fix, same reasoning as libos_wad_viewer.c's own comment).
#
# src/fb.c/src/fb_console.c/src/libos_fb.c are the same framebuffer/text-
# console/mapping code the shell and WAD viewer targets above already link
# in unmodified.
ring3_embed=0
build_ring3_link_target libos_snake src/libos_snake "" "" \
  src/libos_snake/libos_snake.c src/fb.c src/fb_console.c src/libos_fb.c
ring3_embed=1

echo "[2f2/7] Build per-program volume demo LibOS (SCRUM-237)"
# The live demonstration that each LibOS can own a filesystem: one program,
# packaged twice below (step [2g/7]) with different volume slots, each copy
# linking its own ExoFS (the same src/libos_fs/ set and libc-shim slice the
# shell links -- see that step's comment for why it is that many files) and
# mounting only the sectors the kernel assigned it. Blobs are built for the
# packager and not linked into the kernel, like Snake and the clock above;
# `run voldemoa.exo` / `run voldemob.exo` from the shell start the copies.
# libos_voldemo.c MUST come first (entry point at .text offset 0).
ring3_embed=0
build_ring3_link_target libos_voldemo src/libos_voldemo "" "" \
  src/libos_voldemo/libos_voldemo.c src/fb.c src/fb_console.c src/libos_fb.c \
  src/stdlib.c src/stdio.c src/string.c src/ctype.c \
  src/errno.c src/fpconv.c src/libos_heap.c src/libos_page_alloc.c \
  src/libos_fs/exofs_volume.c src/libos_fs/exofs_fat.c \
  src/libos_fs/exofs_name.c src/libos_fs/exofs_dirent.c \
  src/libos_fs/exofs_path.c src/libos_fs/exofs_dir.c \
  src/libos_fs/exofs_file.c src/libos_fs/exofs_blockdev.c
ring3_embed=1

echo "[2f/7] Build Doom LibOS (SCRUM-66)"
# The convergence point: the vendored engine (src/doom/, SCRUM-63/-64), the
# libc shim (SCRUM-51/-65), the WAD mount (SCRUM-73), the doomgeneric timer
# half (SCRUM-74) and the I_Error/I_Quit back end (SCRUM-83) linked into one
# ring-3 image, through the same build_ring3_link_target() mechanism as every
# demo LibOS above. Unconditional and ahead of step 3 for the same reason
# they are: src/syscall_launch.c #includes the generated
# src/libos_doom/libos_doom_layout.h.
#
# Two things differ from every other target here:
#
#   "-msse -msse2 -w" -- Doom needs SSE. m_config.c's M_GetFloatVariable()
#     returns a float, and the x86_64 SysV ABI returns float in xmm0 with no
#     alternative encoding, so -mno-sse (which probe_cflags inherits from the
#     kernel's CFLAGS) cannot compile it. docker/scripts/build-doom.sh's
#     header comment has the full argument, including why the kernel keeps
#     -mno-sse and why that is load-bearing rather than incidental. The
#     runtime half has been satisfied since SCRUM-177 set CR4.OSFXSR/
#     OSXMMEXCPT in _start64. -w because this is vendored third-party source
#     compiled with -Wall -Wextra; build-doom.sh passes -w for the same
#     reason.
#
#   src/doom as extra_inc -- the engine's own headers.
#
# SOURCE ORDER. Every other target leads with the file defining its entry
# point, per build_ring3_link_target()'s $5.. doc. This one leads with
# src/doomgeneric_exo.c instead, and the difference is deliberate:
#
#   .data offset 0 -- no longer load-bearing (SCRUM-75): g_doom_params, the
#     WAD launch params this ordering used to protect, is gone; the order is
#     kept only so the .text.entry arrangement below stays unchanged.
#
#   .text offset 0 -- libos_build_image() enters at the base of the code blob.
#     libos_doom_main() gets there via __attribute__((section(".text.entry")))
#     and the linker script's explicit *(.text.entry) first (see
#     tests/kernel/ring3_link_target.ld.in), which is independent of command
#     line order.
#
# So the two offsets are claimed by two different files through two different
# mechanisms. Reorder this list and the params patch silently lands on
# whatever global leads the new first file -- DG_Init would then report an
# unpatched launch, which is at least loud, but only because that sentinel
# exists.
#
# The shim list is deliberately the same one docker/scripts/link-doom.sh
# carries, because that script is the gate proving this set resolves with no
# undefined symbols; add a file here without adding it there and the gate
# stops speaking for this link.
build_ring3_link_target libos_doom src/libos_doom src/doom "-msse -msse2 -w" \
  src/doomgeneric_exo.c \
  src/libos_doom/libos_doom.c \
  src/stdio.c src/stdlib.c src/string.c src/ctype.c src/errno.c \
  src/fpconv.c src/doom_net_stub.c \
  src/doom_wad.c src/wad.c src/doom_panic.c src/doom_keymap.c \
  src/doom_sound.c src/doom_sfx_tone.c \
  src/doom_sound_pcm.c src/doom_dmx.c src/doom_args.c \
  src/libos_doom/doom_midi.c src/libos_doom/doom_genmidi.c \
  src/libos_doom/doom_opl.c src/nuked_opl3/opl3.c \
  src/libos_doom/doom_sound_music.c \
  src/libos_heap.c src/libos_page_alloc.c src/libos_fb.c \
  src/libos_fs/exofs_volume.c src/libos_fs/exofs_fat.c \
  src/libos_fs/exofs_name.c src/libos_fs/exofs_dirent.c \
  src/libos_fs/exofs_path.c src/libos_fs/exofs_dir.c \
  src/libos_fs/exofs_file.c src/libos_fs/exofs_blockdev.c \
  src/libos_fs/exo_file.c src/libos_fs/exo_file_stdio.c \
  src/libos_fs/exofs_attach.c \
  src/doom/*.c

# SCRUM-301: Doom's launch arguments are patched over offset 0 of .data
# (docs/libos-authoring.md 4.3), and that offset belongs to whichever global
# the link puts first. Assert it is g_dg_launch_args rather than trust the
# source order: a misplaced one patches some other variable, and Doom starts
# with the arguments silently lost.
doom_data_vma="$(x86_64-elf-objdump -h build/libos_doom.elf | awk '$2 == ".data" { print $4 }')"
doom_args_sym="$(nm_symbol_value build/libos_doom.elf g_dg_launch_args)"
if [[ -z "$doom_data_vma" || -z "$doom_args_sym" ||
      $(( 16#$doom_data_vma )) -ne $(( 16#$doom_args_sym )) ]]; then
  echo "    ERROR: g_dg_launch_args is not at offset 0 of libos_doom's .data"
  echo "           (.data at 0x${doom_data_vma:-?}, g_dg_launch_args at 0x${doom_args_sym:-?})."
  echo "           It must be the first variable in src/doomgeneric_exo.c, and"
  echo "           that file first in the link, or run's arguments never arrive."
  exit 1
fi
doom_params_len="$(sed -n 's/^#define DG_LAUNCH_ARGS_MAX \([0-9]*\)u\?$/\1/p' \
                   src/doomgeneric_exo.h)"
if [[ -z "$doom_params_len" ]]; then
  echo "    ERROR: could not read DG_LAUNCH_ARGS_MAX from src/doomgeneric_exo.h"
  exit 1
fi

echo "[2g/7] Package ring-3 targets and write the disk image (SCRUM-230, SCRUM-231)"
# Ordering: this step must stay AFTER every target it packages (the disk image
# is no longer produced early -- step [1b/7] only builds the tool), which is
# why it sits below the Doom build rather than next to Snake's.
#
# Every package is built from what build_ring3_link_target() already left in
# build/ (<name>_code.bin, <name>_data.bin, and <NAME>_BSS_LEN in the generated
# layout header), so there is no second extraction path. Page counts in the
# manifest are derived from those blobs by tools/exopkg (image pages + stack,
# plus heap slack) -- measured, not guessed; SCRUM-232 owns real admission
# policy. Same native-gcc, no "-I src" rule as tools/mkexofsimg above.
gcc -std=c99 -O2 -Wall -Wextra -Werror \
  tools/exopkg/main.c -o build/exopkg
mkdir -p build/packages
rm -f build/packages/*.exo

# package_ring3_target <target> <layout dir> <package name> <want> [exopkg opts]
#   <target> is the build_ring3_link_target name (libos_snake, ...).
package_ring3_target() {
  local name="$1" dir="$2" pkg="$3" want="$4"
  shift 4
  local macro bss_len
  macro="$(echo "$name" | tr '[:lower:]' '[:upper:]')_BSS_LEN"
  bss_len="$(sed -n "s/^#define $macro \([0-9]*\)$/\1/p" "$dir/${name}_layout.h")"
  if [[ -z "$bss_len" ]]; then
    echo "    ERROR: could not read $macro from $dir/${name}_layout.h"
    exit 1
  fi
  build/exopkg "build/packages/$pkg" "build/${name}_code.bin" \
    "build/${name}_data.bin" "$bss_len" "$want" "$@"
  if [[ ! -s "build/packages/$pkg" ]]; then
    echo "    ERROR: build/packages/$pkg is missing or empty"
    exit 1
  fi
  build/exopkg --check "build/packages/$pkg"
}

# Launch params struct = libos_wad_params_t (src/libos_wad_params.h): two u64.
# "wad" (SCRUM-232) is the manifest's request for the IWAD mapping and the
# params patch, which is what lets Doom and the WAD viewer launch via `run`.
# Add Tetris (SCRUM-183) / the calculator here when their targets exist.
package_ring3_target libos_snake      src/libos_snake      snake.exo   fb,kbd
package_ring3_target libos_clock      src/libos_clock      clock.exo   fb,kbd
package_ring3_target libos_top        src/libos_top        top.exo     fb,kbd
package_ring3_target libos_hello      src/libos_hello      hello.exo   fb,kbd
package_ring3_target libos_crash      src/libos_crash      crash.exo   fb,kbd
package_ring3_target libos_wad_viewer src/libos_wad_viewer wadview.exo fb,disk,kbd,wad \
  --params-len 16
# SCRUM-267: Doom reads the IWAD off the program volume (progvol) and keeps
# its savegames and config in a private volume of its own. SCRUM-280: two
# slots, so a second Doom running alongside the first gets saves of its own
# rather than -EBUSY. EXO_VOLUME_SLOT_DOOM/EXO_VOLUME_SLOTS_DOOM in
# src/exo_volume.h: change both together.
# SCRUM-301: --params-len is the launch arguments buffer (DG_LAUNCH_ARGS_MAX in
# src/doomgeneric_exo.h), which `run doom -iwad doom2.wad` fills in.
package_ring3_target libos_doom       src/libos_doom       doom.exo    fb,disk,kbd,progvol \
  --sound-voices 8 --volume-slot 2 --volume-slots 2 --volume-sectors 8192 \
  --params-len "$doom_params_len"
# SCRUM-237: one program, two packages, each requesting a private volume
# (docs/architecture.md, src/exo_volume.h). Only the slot differs.
package_ring3_target libos_voldemo    src/libos_voldemo    voldemoa.exo fb,disk,kbd \
  --volume-slot 0 --volume-sectors 8192
package_ring3_target libos_voldemo    src/libos_voldemo    voldemob.exo fb,disk,kbd \
  --volume-slot 1 --volume-sectors 8192

# Every package goes on the program volume under its own file name.
pkg_args=()
for f in build/packages/*.exo; do
  pkg_args+=("$f" "$(basename "$f")")
done
# Extra IWADs for testing Doom against something other than freedoom2:
# tools/import-wads.sh fills wads/ (git-ignored) from an archive. They go on
# the install disk below, not the system volume -- `install doom2.wad` copies
# one across -- and when any exist the system volume is formatted out to the
# end of its region, so there is room to install them.
wad_args=()
sys_min_sectors=""
for f in wads/*.wad; do
  [[ -f "$f" ]] || continue
  wad_args+=("$f" "$(basename "$f")")
done
if (( ${#wad_args[@]} > 0 )); then
  prog_vol_end="$(sed -n 's/^#define EXO_VOLUME_REGION_BASE_LBA \([0-9]*\)u\?$/\1/p' \
                  src/exo_volume.h)"
  sys_min_sectors=$(( prog_vol_end - wad_base_lba ))
  echo "    $(( ${#wad_args[@]} / 2 )) extra WAD(s) from wads/ staged on the install disk"
fi
MKEXOFSIMG_MIN_SECTORS="$sys_min_sectors" \
  build/mkexofsimg build/exodoom_disk.img "$WAD_PATH" "$wad_file" "$wad_base_lba" \
  "${pkg_args[@]}"

# SCRUM-237: the per-program volume slots (src/exo_volume.h) sit past the
# program volume. mkexofsimg sizes the image to end with that volume, so grow
# it (sparse -- the slots stay unformatted until a program that owns one first
# runs and formats it) to cover every slot, or the kernel would hand a program
# an extent the drive does not have. Read from the header like
# LIBOS_WAD_DISK_BASE_LBA above, so there is one number.
vol_h=src/exo_volume.h
vol_base="$(sed -n 's/^#define EXO_VOLUME_REGION_BASE_LBA \([0-9]*\)u\?$/\1/p' "$vol_h")"
vol_slot="$(sed -n 's/^#define EXO_VOLUME_SLOT_SECTORS *\([0-9]*\)u\?.*$/\1/p' "$vol_h")"
vol_max="$(sed -n 's/^#define EXO_VOLUME_MAX_SLOTS *\([0-9]*\)u\?.*$/\1/p' "$vol_h")"
if [[ -z "$vol_base" || -z "$vol_slot" || -z "$vol_max" ]]; then
  echo "    ERROR: could not read the volume region layout from $vol_h"
  exit 1
fi
vol_end_bytes=$(( (vol_base + vol_slot * vol_max) * 512 ))
if [[ "$(stat -c %s build/exodoom_disk.img)" -lt "$vol_end_bytes" ]]; then
  truncate -s "$vol_end_bytes" build/exodoom_disk.img
fi

# The disk behind every QEMU line's `-device usb-storage` (SCRUM-245,
# docs/drivers/usb.md section 2). Blank for now -- QEMU only needs the file to
# exist; SCRUM-247 has the packer write an ExoFS volume of .exo packages here.
# Created only when missing, so whatever a developer put on it survives a
# rebuild.
[[ -f build/usb.img ]] || truncate -s 16M build/usb.img

# The second IDE drive behind every QEMU line's $(QEMU_DISK2_ARGS) (SCRUM-244):
# block device 1, the install-stick stand-in. SCRUM-233: an ExoFS volume at
# LBA 0 holding the IWAD and every package, which the shell's `install` copies
# onto the system volume. Rewritten on every build (mkexofsimg truncates its
# output), because the multidisk and shell_install KUnit suites reformat the
# whole drive on a test boot; the next build puts the packages back.
build/mkexofsimg build/exodoom_disk2.img "$WAD_PATH" "$wad_file" 0 \
  "${pkg_args[@]}" "${wad_args[@]}"

echo "[3/7] Compile C sources"

# -DEXO_KERNEL selects the kernel view of src/exo_syscall.h (numbers, shared
# structs and error codes, no user-side `syscall` stubs).  It lives here rather
# than in a per-file #define so it is guaranteed to precede every transitive
# include of the header in a kernel TU -- a #define after the first include
# would be too late.  tests/kernel/*.c gets it too (see below): those TUs link
# into the kernel and run in ring 0, so the LibOS view is the wrong default
# there -- a stub reaching a real `syscall` with IA32_LSTAR unset would triple
# fault.
#
# -I src (SCRUM-74): src/doomgeneric_exo.c is ExoDoom's doomgeneric platform
# file, and it includes doomgeneric's own header for the DG_* prototypes
# rather than restating them -- src/doom/doomgeneric.h in turn includes
# <stdlib.h>, which only resolves to the shim's src/stdlib.h with src/ on the
# angle-bracket path. Every other src/*.c reaches its headers with quoted
# includes and is unaffected; src/ holds no header that shadows one of GCC's
# freestanding four (stddef/stdint/stdarg/limits), so nothing is redirected
# by this that was not already coming from src/.
_compile_kernel_c_one() {
  local c="$1" o="$2"
  echo "    CC $(basename "$c")"
  x86_64-elf-gcc -c "$c" -o "$o" "${CFLAGS[@]}" -I src -DEXO_KERNEL
}

cmds=()
for c in src/*.c; do
  o="build/$(basename "${c%.c}.o")"
  objs+=("$o")
  cmds+=("$(qcmd _compile_kernel_c_one "$c" "$o")")
done
run_parallel "${cmds[@]}" || { echo "    ERROR: kernel C compile failed"; exit 1; }

# Assemble every other src/*.s.  boot.s is excluded because it is handled
# above with its own flags; everything else (isr.s, syscall_entry.s, ...) is
# picked up automatically, the same way src/*.c is.
#
# Run through the C preprocessor first (`-x assembler-with-cpp`, same as the
# tests/kernel/*.s loop below), rather than handed to `as` directly (SCRUM-108):
# libos_enter.s and context_switch.s #include libos_launch.h so both share
# LIBOS_LAUNCH_RFLAGS/_USER_SS/_USER_CS with the C side instead of a
# hand-copied literal that can drift from it, the same reason the test-probe
# loop already does this. A file with nothing to include still assembles
# fine: cpp with no macros used is a no-op.
_assemble_kernel_s_one() {
  local s="$1" pp="$2" o="$3"
  echo "    AS $(basename "$s")"
  x86_64-elf-gcc -E -P -x assembler-with-cpp -I src -DEXO_KERNEL "$s" -o "$pp"
  x86_64-elf-as "$pp" -o "$o"
}

cmds=()
for s in src/*.s; do
  [[ "$s" == "src/boot.s" ]] && continue
  pp="build/$(basename "${s%.s}.pp.s")"
  o="build/$(basename "${s%.s}.o")"
  objs+=("$o")
  cmds+=("$(qcmd _assemble_kernel_s_one "$s" "$pp" "$o")")
done
run_parallel "${cmds[@]}" || { echo "    ERROR: kernel assembly failed"; exit 1; }

echo "[3a/7] Compile ExoFS into the kernel (SCRUM-189, SCRUM-190)"
# src/libos_fs/ is the ported FAT-like filesystem. It is LibOS-space code by
# design (the kernel knows sectors; this library decides what a file is), so
# it deliberately lives in a subdirectory, which step 3's `src/*.c` glob
# never descends into.
#
# Unconditional as of SCRUM-190, not TESTING-only: src/syscall_launch.c's
# LAUNCH_NEEDS_WAD path now mounts the ExoFS volume written by step [2e2/7] and
# reads /freedoom2.wad off it at ring 0, on every normal boot, not just
# under the KUnit harness. -DEXO_KERNEL picks the in-process
# exo_syscall_dispatch() form of src/libos_fs/exofs_blockdev.c's disk I/O
# rather than the inline `syscall` stubs (see that file's own #ifdef
# EXO_KERNEL comment, and src/libos_page_alloc.c's, for why a ring-0 caller
# must not execute a stub: `sysretq` forces CPL 3 on return).
#
# The shell target (step [2c/7], SCRUM-202) is now a second, independent
# ring-3 compile of these same sources -- its own object files
# (build/shell_exofs_*.o via build_ring3_link_target's naming), not these
# kernel-view ones, so the two coexist with no symbol collision. The glob
# also takes in exo_file.c, the descriptor layer (SCRUM-44), which the
# exo_file KUnit suite drives through this kernel-view build. Step [3b5/7] below, TESTING-only, keeps
# proving ExoFS stays portable to a ring-3 target with nothing more than a
# build_ring3_link_target call -- which is exactly what step [2c/7] now is.
_compile_exofs_one() {
  local c="$1" o="$2"
  echo "    CC $(basename "$c") (exofs)"
  x86_64-elf-gcc -c "$c" -o "$o" "${CFLAGS[@]}" -I src/ -DEXO_KERNEL
}
cmds=()
for c in src/libos_fs/*.c; do
  o="build/exofs_$(basename "${c%.c}.o")"
  objs+=("$o")
  cmds+=("$(qcmd _compile_exofs_one "$c" "$o")")
done
run_parallel "${cmds[@]}" || { echo "    ERROR: exofs compile failed"; exit 1; }

if [[ "${TESTING:-0}" == "1" ]]; then
  echo "[3b/7] Build LibOS C probe (SCRUM-173)"
  # tests/kernel/libos_c_probe/ is its own directory, not tests/kernel/*.c,
  # specifically so the shared test-compile loop below (step 3c) never needs
  # to know this file exists -- docs/testing.md's "no build-script change needed to
  # add a test file" promise stays true for that loop; this probe simply
  # isn't a file the loop's glob ever sees, rather than an exception it has
  # to special-case.
  build_ring3_link_target libos_c_probe tests/kernel/libos_c_probe "" "" \
    tests/kernel/libos_c_probe/libos_c_probe.c

  echo "[3b2/7] Build libc shim probe (SCRUM-51)"
  # Same mechanism as the libos_c_probe step just above -- a second,
  # independent link target at LIBOS_LAUNCH_CODE_VADDR/_DATA_VADDR -- but
  # this one links in the *actual* libc shim sources (SCRUM-51's real
  # subject) rather than a single throwaway probe function: src/stdlib.c,
  # src/stdio.c, src/string.c, src/ctype.c, plus the LibOS allocators they
  # now sit on, src/libos_heap.c and src/libos_page_alloc.c (SCRUM-37/-38),
  # plus src/libos_fb.c (SCRUM-36), the framebuffer-mapping helper built on
  # exo_fb_acquire/exo_page_map the same way libos_heap.c is built on
  # libos_page_alloc.c.
  #
  # Compiled WITHOUT -DEXO_KERNEL -- unlike every other src/*.c compile in
  # this script (step 3 above always passes it) -- which is what flips
  # stdlib.c's malloc/free/realloc onto libos_heap_alloc/_free/_realloc,
  # stdio.c's printf onto exo_serial_write(), and libos_page_alloc.c's
  # do_page_*() onto the real exo_page_alloc()/exo_page_map()/... `syscall`
  # stubs instead of the in-process exo_syscall_dispatch() call those files
  # use when built into the kernel for their own SCRUM-37/-38 unit tests
  # (see each file's own #ifdef EXO_KERNEL comment). Each source needs its
  # own object file distinct from the kernel-side build/<name>.o step 3
  # already produced, hence build_ring3_link_target's libc_shim_probe_
  # prefix on every object it compiles.
  #
  # libc_shim_probe.c MUST come first in this list -- see
  # build_ring3_link_target's own comment on why source order determines
  # entry_vaddr.
  # src/errno.c and src/fpconv.c are SCRUM-65 additions to this list, and
  # they are here because src/stdio.c and src/stdlib.c grew real dependencies
  # on them rather than because anything in the probe calls them directly:
  # fopen/fseek/ftell set errno (which src/errno.h resolves to exo_errno), and
  # %f / atof route through exo_fmt_f64 / exo_parse_f64. Leaving them out is
  # not a compile error anywhere -- it is an undefined reference at THIS
  # target's link step, which is how CI found it.
  shim_dir=tests/kernel/libc_shim_probe
  build_ring3_link_target libc_shim_probe "$shim_dir" "$shim_dir" "" \
    "$shim_dir/libc_shim_probe.c" \
    src/stdlib.c src/stdio.c src/string.c src/ctype.c \
    src/errno.c src/fpconv.c \
    src/libos_heap.c src/libos_page_alloc.c src/libos_fb.c

  echo "[3b3/7] Compile Doom's reference data tables (SCRUM-41, SCRUM-211)"
  # Two of the four files under src/doom/ that the kernel image links (d_loop.c
  # and d_net.c, step 3d below, are the others), and only in a TESTING build.
  # tests/kernel/test_fixed_math_k.c is SCRUM-41's acceptance
  # test: it regenerates finesine/finecosine/finetangent/tantoangle through
  # src/fixed_math.c and compares all 24,577 entries against the vendored
  # chocolate-doom data, which is what the ticket means by "verified against
  # reference".  Hand-copying a few spot values into the test instead would
  # verify the shape of the curve and nothing else.
  #
  # This is a deliberate exception to "nothing in src/doom/ links into
  # build/exodoom", and a narrow one: tables.c is pure const integer arrays
  # with no libc and no engine dependency, so it needs none of the shim the
  # other 78 files are still waiting on (docs/libc_audit.md), and it compiles
  # clean under the kernel's own -mno-sse CFLAGS.  It is compiled here rather
  # than left to step 3's `src/*.c` glob because that glob deliberately does
  # not descend into src/doom/, and it stays inside the TESTING block so a
  # shipped kernel still links nothing from the vendored tree.
  #
  # -I src/doom is what step 3's loop does not pass: tables.c includes the
  # engine's own tables.h/m_fixed.h/doomtype.h, which in turn reach the libc
  # shim headers via -I src.
  echo "    CC tables.c (doom reference data)"
  x86_64-elf-gcc -c src/doom/tables.c -o build/doom_tables.o \
    "${CFLAGS[@]}" -I src/ -I src/doom -DEXO_KERNEL
  objs+=("build/doom_tables.o")

  # sounds.c is the second application of that same exception, for the same
  # kind of reason (SCRUM-211).  tests/kernel/test_doom_dmx_k.c has to prove
  # the DMX decoder resolves a real sfxenum_t -- not a string a test made up --
  # to its DS* lump, and the enum-to-lump-name mapping lives nowhere but
  # S_sfx[] in this file.  src/doom_dmx.c deliberately does NOT reference
  # S_sfx[] (it takes the sfx name, so it stays linkable in a shipped kernel
  # where nothing from src/doom/ exists -- see src/doom_dmx.h), which leaves
  # the test as the only place the enum leg can be exercised at all.
  #
  # It qualifies on the same terms as tables.c: S_sfx[]/S_music[] are const-ish
  # data with no engine dependency and no floats, its only includes are
  # <stdlib.h>, doomtype.h and sounds.h (all reachable through the shim with
  # the same -I flags), and it defines no function, so it cannot drag in an
  # undefined reference.
  echo "    CC sounds.c (doom sfx name table)"
  x86_64-elf-gcc -c src/doom/sounds.c -o build/doom_sounds.o \
    "${CFLAGS[@]}" -I src/ -I src/doom -DEXO_KERNEL
  objs+=("build/doom_sounds.o")

  # memio.c + mus2mid.c + the music reader are the third application of that
  # exception (SCRUM-215).  The reader, src/libos_doom/doom_midi.c, calls
  # mus2mid() directly, so it is ring-3 code that the src/ glob deliberately
  # never sees; tests/kernel/test_doom_midi_k.c needs it here to prove a MUS
  # lump converts to the same events as its hand-written MIDI twin, and the
  # converter is the vendored mus2mid(), not something a test can stand in
  # for.  A shipped kernel still links none of the three.
  #
  # memio.c allocates through Z_Malloc/Z_Free, which is the zone allocator the
  # kernel cannot link; tests/kernel/z_zone_shim.c backs those two symbols
  # with kmalloc/kfree for this build only.
  #
  # The GENMIDI instrument decoder (SCRUM-216) rides along: it is ring-3 code
  # for the same reason (its only consumer is the OPL3 synth in libos_doom),
  # and tests/kernel/test_doom_genmidi_k.c runs it from ring 0.  It needs no
  # shim -- it allocates nothing.
  #
  # So does the synth that consumes both (SCRUM-217): the MIDI-to-OPL driver
  # and the vendored Nuked-OPL3 core it drives, for
  # tests/kernel/test_doom_opl_k.c.  Both are integer-only, which is why the
  # ticket chose Nuked over DOSBox's double-based OPL, and both compile clean
  # under these -mno-sse CFLAGS with -Wextra; neither allocates.
  for f in src/doom/memio.c src/doom/mus2mid.c src/libos_doom/doom_midi.c \
           src/libos_doom/doom_genmidi.c src/libos_doom/doom_opl.c \
           src/libos_doom/doom_sound_music.c \
           src/nuked_opl3/opl3.c; do
    echo "    CC $(basename "$f") (music conversion)"
    x86_64-elf-gcc -c "$f" -o "build/doom_mus_$(basename "${f%.c}").o" \
      "${CFLAGS[@]}" -I src/ -I src/doom -DEXO_KERNEL
    objs+=("build/doom_mus_$(basename "${f%.c}").o")
  done

  # The shell's help matcher/formatter (SCRUM-263) is ring-3 code the src/
  # glob never sees either; tests/kernel/test_shell_help_k.c runs it from
  # ring 0. It makes no syscalls and calls no libc, so it needs no shim.
  echo "    CC shell_help.c (shell help)"
  x86_64-elf-gcc -c src/shell/shell_help.c -o build/shell_help.o \
    "${CFLAGS[@]}" -I src/ -DEXO_KERNEL
  objs+=("build/shell_help.o")

  # The `install` copy (SCRUM-233), for tests/kernel/test_shell_install_k.c.
  # Unlike shell_help.c it calls ExoFS, which the kernel already links
  # (step [3a/7]).
  echo "    CC shell_install.c (shell install)"
  x86_64-elf-gcc -c src/shell/shell_install.c -o build/shell_install.o \
    "${CFLAGS[@]}" -I src/ -DEXO_KERNEL
  objs+=("build/shell_install.o")

  # The shell's mount table and path router (SCRUM-266), for
  # tests/kernel/test_shell_mount_k.c. Pure logic: no syscalls, no libc.
  echo "    CC shell_mount.c (shell mount)"
  x86_64-elf-gcc -c src/shell/shell_mount.c -o build/shell_mount.o \
    "${CFLAGS[@]}" -I src/ -DEXO_KERNEL
  objs+=("build/shell_mount.o")

  # The shell's errno wording (SCRUM-271), for tests/kernel/test_shell_err_k.c.
  # Pure logic: no syscalls, no libc.
  echo "    CC shell_err.c (shell errors)"
  x86_64-elf-gcc -c src/shell/shell_err.c -o build/shell_err.o \
    "${CFLAGS[@]}" -I src/ -DEXO_KERNEL
  objs+=("build/shell_err.o")

  # The shell's command history ring (SCRUM-273), for
  # tests/kernel/test_shell_hist_k.c. Pure logic: no syscalls, no libc.
  echo "    CC shell_hist.c (shell history)"
  x86_64-elf-gcc -c src/shell/shell_hist.c -o build/shell_hist.o \
    "${CFLAGS[@]}" -I src/ -DEXO_KERNEL
  objs+=("build/shell_hist.o")

  # The shell's Tab-completion matching (SCRUM-274), for
  # tests/kernel/test_shell_complete_k.c. Pure logic; uses shell_ci_prefix()
  # from shell_help.c, which is linked above.
  echo "    CC shell_complete.c (shell Tab completion)"
  x86_64-elf-gcc -c src/shell/shell_complete.c -o build/shell_complete.o \
    "${CFLAGS[@]}" -I src/ -DEXO_KERNEL
  objs+=("build/shell_complete.o")

  # The layout manifest parser (SCRUM-294), for
  # tests/kernel/test_shell_layout_cfg_k.c. Pure logic: no syscalls, no libc.
  echo "    CC shell_layout_cfg.c (layout manifest)"
  x86_64-elf-gcc -c src/shell/shell_layout_cfg.c -o build/shell_layout_cfg.o \
    "${CFLAGS[@]}" -I src/ -DEXO_KERNEL
  objs+=("build/shell_layout_cfg.o")

  # `run` argument text to launch params (SCRUM-301), for
  # tests/kernel/test_shell_run_args_k.c. Pure logic: no syscalls, no libc.
  echo "    CC shell_run_args.c (run arguments)"
  x86_64-elf-gcc -c src/shell/shell_run_args.c -o build/shell_run_args.o \
    "${CFLAGS[@]}" -I src/ -DEXO_KERNEL
  objs+=("build/shell_run_args.o")

  echo "[3b5/7] Gate: ExoFS still builds as a ring-3 target (SCRUM-189)"
  # Step [3a/7] above (now unconditional, SCRUM-190) compiles ExoFS one way
  # only -- WITH -DEXO_KERNEL, for both the kernel's own launch-time disk
  # read and tests/kernel/test_exofs_k.c. The real ring-3 consumer now
  # exists (the shell target, step [2c/7], SCRUM-202), but this gate still
  # earns its keep: it catches a kernel-only dependency creeping into
  # src/libos_fs/ at the moment it is introduced, rather than at the next
  # full rebuild of the shell target, which may be a while after whatever
  # broke it. exo_file.c (SCRUM-44) is covered here too: no ring-3 target
  # links it until the FILE* shim (SCRUM-42), so this gate is its only
  # ring-3 build.
  #
  # So: compile every source a second time with probe_cflags (the ring-3
  # CFLAGS, -mcmodel=large) and WITHOUT -DEXO_KERNEL, which selects the
  # inline `syscall` stub form of exofs_blockdev.c, then check what the
  # objects still need from outside src/libos_fs/. The allowlist below is
  # exactly what a ring-3 link target already provides: the libc shim
  # (src/string.c) and the LibOS heap (src/libos_heap.c). Anything else
  # appearing here means ExoFS has picked up a dependency that exists only
  # inside the kernel image -- which is the failure this gate is for, and
  # the message says so rather than just printing a symbol name.
  #
  # Objects go to a scratch dir and are never added to $objs: the kernel
  # image links the -DEXO_KERNEL build, not this one.
  exofs_r3_allowed="exo_stdio_set_backend libos_heap_alloc libos_heap_free memcmp memcpy memset strlen"
  rm -rf build/exofs_ring3 && mkdir -p build/exofs_ring3
  _compile_exofs_ring3_one() {
    local c="$1" o="$2"
    echo "    CC $(basename "$c") (exofs, ring-3 view)"
    x86_64-elf-gcc -c "$c" -o "$o" "${probe_cflags[@]}" -I src/
  }
  cmds=()
  for c in src/libos_fs/*.c; do
    cmds+=("$(qcmd _compile_exofs_ring3_one "$c" \
                   "build/exofs_ring3/$(basename "${c%.c}.o")")")
  done
  run_parallel "${cmds[@]}" || {
    echo "    ERROR: ExoFS no longer compiles without -DEXO_KERNEL."
    echo "           src/libos_fs/ is LibOS-space code; see exofs_blockdev.h."
    exit 1
  }

  # nm -u lists undefined symbols. exofs_* and exo_file_* ones resolve within
  # the library itself once all the objects are linked together, so drop them
  # and judge what is left. exo_stdio_set_backend (src/stdio.c, the libc shim)
  # is what src/libos_fs/exo_file_stdio.c plugs into (SCRUM-42/75).
  exofs_r3_undef=$(x86_64-elf-nm -u build/exofs_ring3/*.o \
                   | awk '{ print $2 }' | sort -u \
                   | grep -v -e '^exofs_' -e '^exo_file_' || true)
  exofs_r3_bad=""
  for sym in ${exofs_r3_undef}; do
    case " ${exofs_r3_allowed} " in
      *" ${sym} "*) ;;
      *) exofs_r3_bad="${exofs_r3_bad} ${sym}" ;;
    esac
  done
  if [[ -n "${exofs_r3_bad}" ]]; then
    echo "    ERROR: ExoFS depends on symbols a ring-3 target cannot provide:"
    for sym in ${exofs_r3_bad}; do echo "             ${sym}"; done
    echo "           Either it belongs in the libc shim / libos_heap, or it is"
    echo "           kernel-only and does not belong in src/libos_fs/ at all."
    exit 1
  fi
  echo "    OK: ring-3 view needs only:${exofs_r3_undef//$'\n'/ }"

  echo "[3c/7] Compile kernel test sources"
  # Kernel view by default -- these run in ring 0.  The one TU that needs
  # the LibOS view (test_exo_syscall_k.c, which instantiates the stubs)
  # #undefs it before its first include.
  _compile_test_c_one() {
    local c="$1" o="$2"
    echo "    CC $(basename "$c")"
    x86_64-elf-gcc -c "$c" -o "$o" "${CFLAGS[@]}" -I src/ -DEXO_KERNEL
  }
  cmds=()
  for c in tests/kernel/*.c; do
    o="build/$(basename "${c%.c}.o")"
    objs+=("$o")
    cmds+=("$(qcmd _compile_test_c_one "$c" "$o")")
  done
  run_parallel "${cmds[@]}" || { echo "    ERROR: kernel test C compile failed"; exit 1; }

  # Test-only assembly (ring3_probe.s, libos_launch_probe.s, ...).  Lives
  # under tests/ rather than src/ so it cannot leak into a shipped kernel.
  #
  # Run through the C preprocessor first (`-x assembler-with-cpp`, which
  # predefines __ASSEMBLER__) rather than handed to `as` directly: probes
  # that need a syscall number or a LibOS-window constant #include the real
  # kernel header (exo_syscall.h / libos_launch.h) and reference its actual
  # macro instead of a hand-copied literal that can silently drift from it
  # (SCRUM-50). -DEXO_KERNEL matches every other kernel-side TU so the
  # LibOS-only stub block those headers guard with `#ifndef EXO_KERNEL`
  # -- plain C with inline asm inside, which `as` cannot parse -- is skipped
  # here exactly as it is for a normal kernel .c file. A probe with nothing
  # to include still assembles fine: cpp with no macros used is a no-op.
  _assemble_test_s_one() {
    local s="$1" pp="$2" o="$3"
    echo "    AS $(basename "$s")"
    x86_64-elf-gcc -E -P -x assembler-with-cpp -I src/ -DEXO_KERNEL "$s" -o "$pp"
    x86_64-elf-as "$pp" -o "$o"
  }
  cmds=()
  for s in tests/kernel/*.s; do
    [ -e "$s" ] || continue
    pp="build/$(basename "${s%.s}.pp.s")"
    o="build/$(basename "${s%.s}.o")"
    objs+=("$o")
    cmds+=("$(qcmd _assemble_test_s_one "$s" "$pp" "$o")")
  done
  run_parallel "${cmds[@]}" || { echo "    ERROR: kernel test assembly failed"; exit 1; }

  echo "[3d/7] Compile Doom's tic loop and net glue (SCRUM-97)"
  # Another narrow exception to "nothing in src/doom/ links into
  # build/exodoom", on the same terms as tables.c in step 3b3 above: d_loop.c
  # and d_net.c, TESTING builds only.
  #
  # tests/kernel/test_doom_net_k.c is SCRUM-97's acceptance test -- "no
  # crashes from uninitialized net state" -- and the state in question lives
  # in these two files' statics and stack frames. Testing a copy of the loop
  # would prove the copy; so the real objects are linked and driven from ring
  # 0, with that test TU supplying the engine below them (the 22 globals and
  # 16 functions `nm -u` lists for the pair -- G_Ticker, I_GetTime, players[]
  # and so on). Nothing else in the kernel image defines any of those names,
  # which is what makes it safe to do in one TU; if a later test wants the
  # same fakes, they belong in a shared file, not a second definition.
  #
  # Both compile clean under the kernel's own -mno-sse CFLAGS -- neither
  # touches a float -- so this needs no per-file flag surgery. -w for the
  # same reason the libos_doom target passes it: vendored source, and its
  # sign-compare warnings are upstream's to fix.
  for f in d_loop d_net; do
    echo "    CC $f.c (doom net layer, under test)"
    x86_64-elf-gcc -c "src/doom/$f.c" -o "build/doom_$f.o" \
      "${CFLAGS[@]}" -I src/ -I src/doom -DEXO_KERNEL -w
    objs+=("build/doom_$f.o")
  done
fi

echo "[4/7] Link kernel -> build/exodoom"
x86_64-elf-gcc "${LDFLAGS[@]}" -o build/exodoom \
  "${objs[@]}" -lgcc

echo "[5/7] Sanity check multiboot2 header"
if grub-file --is-x86-multiboot2 build/exodoom; then
  echo "    multiboot2 confirmed"
else
  echo "    ERROR: not a valid multiboot2 kernel"
  exit 1
fi

echo "[6/7] Build ISO staging tree"
# No more freedoom2.wad module here (SCRUM-190): the WAD now lives in
# build/exodoom_disk.img, written by step [2e2/7] (formatted tool built in [1b/7]) and attached as a separate
# QEMU -drive (see Makefile), not staged into the ISO at all.
mkdir -p build/isodir/boot
cp build/exodoom build/isodir/boot/exodoom
cp src/grub.cfg build/isodir/boot/grub/grub.cfg

echo "[7/7] Create ISO -> build/exodoom.iso"
grub-mkrescue -o build/exodoom.iso build/isodir >/dev/null

# A second ISO for real hardware: the disk image goes on it as a GRUB module,
# since the kernel cannot read a laptop's disks or the stick itself
# (src/ramdisk.h). Separate from exodoom.iso because every QEMU target boots that
# one with -m 256M and an IDE disk, where a 160 MiB module would only cost RAM.
# Skipped for tests, which boot exodoom.iso and would not use it.
if [[ "${TESTING:-0}" != "1" ]]; then
  echo "[7b/7] Create USB ISO -> build/exodoom-usb.iso"
  rm -rf build/isodir-usb
  cp -r build/isodir build/isodir-usb
  cp src/grub-usb.cfg build/isodir-usb/boot/grub/grub.cfg
  cp build/exodoom_disk.img build/isodir-usb/boot/exodoom_disk.img
  grub-mkrescue -o build/exodoom-usb.iso build/isodir-usb >/dev/null
  rm -rf build/isodir-usb
  ls -lh build/exodoom-usb.iso
fi

echo "Done:"
ls -lh build/exodoom build/exodoom.iso build/exodoom_disk.img build/exodoom_disk2.img build/usb.img
