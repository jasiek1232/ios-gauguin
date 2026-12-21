#!/bin/sh
# Boot job for the speaker (launchd org.sweet.audiod, tools/launchd-add-audiod.py): runs
# `audiod serve`, which plays what iOS sends to the SweetHaptics "Speaker" device.
#   /var/local/audiod.off      do nothing this boot
#   /var/local/audiod-serve.log, .prev = the boot before; pid in /var/local/audiod.pid
# Waits AUDIOD_BOOT_DELAY seconds (default 30) first, so the DSP's SMMU setup does not overlap
# wland's at boot. If the DSP does not come up (audiod exits within 2 minutes), tries once more
# after a minute: a DSP stopped a moment ago can fail its next start ("adsp: no ready in 30 s").
LOG=/var/local/audiod-serve.log
[ -e /var/local/audiod.off ] && exit 0
sleep "${AUDIOD_BOOT_DELAY:-30}"
[ -e "$LOG" ] && mv -f "$LOG" "$LOG.prev"
for try in 1 2; do
	echo "audiod-boot: try $try at $(date)" >> "$LOG"
	start=$(date +%s)
	/usr/local/bin/audiod serve >> "$LOG" 2>&1 < /dev/null &
	echo $! > /var/local/audiod.pid
	wait $!
	rc=$?
	end=$(date +%s)
	echo "audiod-boot: audiod exited $rc after $((end - start)) s" >> "$LOG"
	[ $((end - start)) -ge 120 ] && exit 0
	[ -e /var/local/audiod.off ] && exit 0
	sleep 60
done
