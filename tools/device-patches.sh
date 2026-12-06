#!/bin/bash
# Adapt a copy of xnu/patches for one device: tools/device-patches.sh DEVICE DIR
#
# The kernel patches are written for sweet. Only a few constants differ per
# device; they are swapped here, in the copied patch files, with same-length
# replacements so every hunk still applies. Each replacement must match the
# expected number of times, or the build stops.
set -euo pipefail
device=$1 dir=$2

swap() {	# swap FILE-GLOB OLD NEW EXPECTED-COUNT
	local f n
	f=$(ls "$dir"/$1)
	n=$(grep -o -- "$2" "$f" | wc -l | tr -d ' ')
	[ "$n" = "$4" ] || { echo "error: $f: '$2' found $n times, expected $4" >&2; exit 1; }
	sed -i.bak "s/$2/$3/g" "$f" && rm -f "$f.bak"
	echo "$(basename "$f"): $2 -> $3 ($n)"
}

case "$device" in
sweet)
	;;
gauguin)
	# Splash framebuffer (reserved-memory cont_splash_region), same 1080x2400 a8r8g8b8 layout.
	swap '0010-sweet-early-framebuffer-debug.patch' 0x9c000000 0xa0000000 3
	swap '0012-sweet-keep-debug-console-after-ttbr0.patch' 0x9c000000 0xa0000000 3
	;;
*)
	echo "error: unknown device '$device' (sweet|gauguin)" >&2
	exit 1
	;;
esac
