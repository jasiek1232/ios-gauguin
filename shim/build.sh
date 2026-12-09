#!/bin/bash
# Build the shim and wrap it in a boot.img v2 that mirrors the stock PixelOS header.
set -euo pipefail
cd "$(dirname "$0")"
CC=aarch64-linux-gnu-gcc
OBJCOPY=aarch64-linux-gnu-objcopy
DEVICE="${DEVICE:-sweet}"
case "$DEVICE" in
sweet|gauguin) ;;
*) echo "error: unknown DEVICE=$DEVICE (sweet|gauguin)" >&2; exit 1 ;;
esac
# Stock DTB from the device's own boot.img (tools/unpack_bootv2.py); kept out of git.
DTB="${DTB:-../dtb/$([ "$DEVICE" = sweet ] && echo boot_unpacked || echo "$DEVICE")/dtb}"
[ -f "$DTB" ] || { echo "error: no stock DTB at $DTB (set DTB=...)" >&2; exit 1; }
# PROBE=cpu: skip the loader/UFS path and run the MMU, PSCI, SMP and GIC probe.
PROBE_FLAGS=""
[ "${PROBE:-}" = cpu ] && PROBE_FLAGS="-DSHIM_PROBE_CPU"
# PROBE=log: after a hung kernel and a forced restart, show its console text from RAM.
[ "${PROBE:-}" = log ] && PROBE_FLAGS="-DSHIM_PROBE_LOG"
# PROBE=touch (gauguin): SPI bring-up and Novatek chip id, results on screen.
[ "${PROBE:-}" = touch ] && PROBE_FLAGS="-DSHIM_PROBE_TOUCH"
# PROBE=usb (gauguin): read-only USB GCC/DWC3 state after fastboot boot.
[ "${PROBE:-}" = usb ] && PROBE_FLAGS="-DSHIM_PROBE_USB"
# PROBE=gpu (gauguin): Adreno 619 stage 1 (GPU CX power, GMU TCM, SMMU ids).
[ "${PROBE:-}" = gpu ] && PROBE_FLAGS="-DSHIM_PROBE_GPU"
# GPU_CONTROL=1 (with PROBE=gpu): only test the probe's reboot-to-fastboot signal.
[ "${PROBE:-}" = gpu ] && [ -n "${GPU_CONTROL:-}" ] && PROBE_FLAGS="$PROBE_FLAGS -DGPU_CONTROL"
# GPU_BISECT=alive: power off 1 s after the HFI start (CPU alive check).
[ "${PROBE:-}" = gpu ] && [ -n "${GPU_SMRDUMP:-}" ] && PROBE_FLAGS="$PROBE_FLAGS -DGPU_SMRDUMP"
# GPU_ATOS=1: SMMU translation test only, no GMU start.
[ "${PROBE:-}" = gpu ] && [ -n "${GPU_ATOS:-}" ] && PROBE_FLAGS="$PROBE_FLAGS -DGPU_ATOS"
[ "${PROBE:-}" = gpu ] && [ "${GPU_BISECT:-}" = alive ] && PROBE_FLAGS="$PROBE_FLAGS -DGPU_BISECT_ALIVE"
# Its GMU firmware is the phone's own a619_gmu.bin (vendor partition dump, gitignored).
GMU_FW_FLAGS=""
if [ "${PROBE:-}" = gpu ]; then
	GMU_FW="${GMU_FW:-$PWD/../research/vendor/x/firmware/a619_gmu.bin}"
	[ -f "$GMU_FW" ] || { echo "error: no GMU firmware at $GMU_FW (set GMU_FW=...)" >&2; exit 1; }
	GMU_FW_FLAGS="-DGMU_FW_PATH=\"$GMU_FW\""
	# 5d: CP microcode and zap shader from the same dump.
	FWDIR="$(dirname "$GMU_FW")"
	for f in a630_sqe.fw a615_zap.mdt a615_zap.b02; do
		[ -f "$FWDIR/$f" ] || { echo "error: no $f in $FWDIR" >&2; exit 1; }
	done
	GMU_FW_FLAGS="$GMU_FW_FLAGS -DSQE_FW_PATH=\"$FWDIR/a630_sqe.fw\" -DZAP_MDT_PATH=\"$FWDIR/a615_zap.mdt\" -DZAP_B02_PATH=\"$FWDIR/a615_zap.b02\""
fi
CFLAGS="$PROBE_FLAGS -DDEVICE_${DEVICE^^} -O2 -ffreestanding -nostdlib -fno-pic -mgeneral-regs-only -mstrict-align -fno-stack-protector -Wall -Wextra"
mkdir -p out
for f in start.S shim.c console.c mmu.c fdt.c loader.c ufs.c logscan.c touchprobe.c usbprobe.c gpuprobe.c; do
	$CC $CFLAGS -c $f -o out/${f%.*}.o
done
$CC $CFLAGS $GMU_FW_FLAGS -c gpufw.S -o out/gpufw.o
# The image runs wherever ABL puts it with no relocation pass: only the
# header's image_size (start.o, linked at 0) may be an absolute address.
abs=$(aarch64-linux-gnu-readelf -r out/shim.o out/console.o out/mmu.o out/fdt.o out/loader.o out/ufs.o out/logscan.o out/touchprobe.o out/usbprobe.o out/gpuprobe.o | grep -c ABS64 || true)
[ "$abs" = 0 ] || { echo "error: $abs absolute relocations in C objects" >&2; exit 1; }
$CC $CFLAGS -static -T shim.ld -Wl,--build-id=none -Wl,--no-warn-rwx-segments -Wl,-N \
	out/start.o out/shim.o out/console.o out/mmu.o out/fdt.o out/loader.o out/ufs.o out/logscan.o out/touchprobe.o out/usbprobe.o out/gpuprobe.o out/gpufw.o -o out/shim.elf
$OBJCOPY -O binary out/shim.elf out/Image
# ABL copies the file; pad to image_size so .bss/stacks exist as zeroed bytes.
size=$(aarch64-linux-gnu-nm out/shim.elf | awk '$3=="_end"{print strtonum("0x"$1)}')
truncate -s "$size" out/Image
# Ramdisk: an xnu payload (tools/mkpayload.py) if given as $1, else an empty
# newc cpio (ABL dislikes a zero-size ramdisk on some builds) -> diagnostics.
if [ -n "${1:-}" ]; then
	cp "$1" out/ramdisk.bin
else
	(cd out && rm -rf rd && mkdir rd && cd rd && find . | cpio -o -H newc --quiet | gzip -9 > ../ramdisk.bin)
fi
mkbootimg --header_version 2 --kernel out/Image --ramdisk out/ramdisk.bin \
	--dtb "$DTB" --base 0 --kernel_offset 0x8000 --ramdisk_offset 0x1000000 \
	--tags_offset 0x100 --dtb_offset 0x1f00000 --pagesize 4096 \
	--os_version 17.0.0 --os_patch_level 2035-06 \
	--cmdline "console=null" -o out/shim-boot.img
# Host render of the console layout.
gcc -O1 -Wall -DDEVICE_${DEVICE^^} -o out/host_test console.c host_test.c && ./out/host_test
ls -l out/Image out/shim-boot.img
