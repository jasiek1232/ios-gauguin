# Porting ios-sweet to gauguin (Xiaomi Mi 10T Lite)

Base: `dipa-studio/ios-sweet` @ 45263be (2026-10-23), cloned in `ios-sweet/`.

> Paths like `backup/`, `dt/` and `device/` are local working folders (partition dumps, live DT); they are kept out of git on purpose.
Device facts read over adb are in `device/` (2026-12-06).

## Phone vs. sweet

| | sweet (Redmi Note 10 Pro), the reference | gauguin (yours), read over adb |
|---|---|---|
| SoC | SM7150 (sm6150 platform), A76 + A55 | SM7250 family, platform `lito`, A77 (0xd0d) + A55 (0x805) |
| RAM | 6/8 GB | ~5.3 GB visible (6 GB model) |
| Panel | 1080x2400 | 1080x2400 ✅ same, so the iPhone X 1125x2436 centring trick carries over |
| Touch | Goodix GT9896 / Focaltech over GENI I2C | **Novatek NT36672C** over GENI SPI: patch 0083 ✅ |
| Keys | qpnp_pon + gpio-keys | qpnp_pon + gpio-keys (same kind; GPIO numbers differ) |
| Haptics | n/a | aw8624 (optional, later) |
| Storage | UFS | UFS; userdata = sda35 |
| Slots | A-only | A-only (`slot_suffix` empty), dynamic partitions |
| Android | 11/12 | MIUI 14, Android 12, kernel 4.19.113 |
| Bootloader | unlocked | unlocked (`verifiedbootstate=orange`) |

## Hardware-specific code to change

Values below were **read from the phone's live device tree** (`dt/live.dts`, taken from `/sys/firmware/fdt`
in Lineage recovery on 2026-12-06). The DT model is "Qualcomm Technologies, Inc. Gauguin", compatible `qcom,lagoon`
(SM7225 / Snapdragon 750G, part of the lito family).

| Where | Constant | sweet | **gauguin (verified)** | Change? |
|---|---|---|---|---|
| `shim/shim.c`, `mkadt.py` | GICD / GICR | 0x17a00000 / 0x17a60000 (+0x100000) | 0x17a00000 / 0x17a60000 (+0x100000), stride 0x20000 | same |
| `shim/ufs.c`, `mkadt.py` | UFS host | 0x01d84000 +0x3000 | 0x01d84000 +0x3000; PHY at 0x01d87000 | same base; check PHY init |
| `shim/shim.c` | PSHOLD | 0x0c264000 | 0x0c264000 | same |
| `shim/shim.c` | IMEM restart_reason | 0x146aa65c | 0x146aa000 + 0x65c = 0x146aa65c | same |
| `console.h`, `mmu.h`, patches 0010/0012, `mkadt.py` | FB (cont_splash) | 0x9c000000 +0x1700000 | **0xa0000000 +0x2300000** | **change** |
| patch 0010 | early-FB end marker | `0x9c000000 + 2368*4320` | recompute from 0xa0000000 and the real stride | **change** |
| `mkadt.py` | RAM banks | 2G low + 0x1_00000000 +0xfcc00000 | 0x80000000 +0x3cc00000, 0xc0000000 +0x40000000, **0x1_00000000 +0x1_00000000** | **change** |
| `mkadt.py` | PHYS_BASE / MEM_SIZE | 0xb0000000 / 0x4d000000 | low region is fragmented (modem ends 0x9b000000, splash 0xa0000000-0xa2400000, disp_rdump 0xac000000-0xad000000, removed_region 0xc0000000-0xc7b00000). Candidates: 0xc7b00000-0x100000000 (~904 MB), or put XNU in the clean 4 GB high bank (`--highmem`) | **change** |
| `mkadt.py`, patch 0078 | CPUs | 8 cores, MPIDR 0x000-0x700 | 8 cores, MPIDR 0x000-0x700 (6x A55 + 2x A77) | same layout |
| patch 0017 | arch timer | 19.2 MHz | 19.2 MHz (0x124f800), PPIs 1/2/3/0 | same |
| patch 0072 | DWC3 | 0x0a600000 | 0x0a600000 (`qcom,dwc-usb3-msm`), GDSC 0x0011a004 | same |
| patch 0072 | USB2 PHY | QUSB2 at 0x088e2000 | **QUSB2 v2 at 0x088e3000** (`qcom,qusb2phy-v2`), also touches 0x0780268, 0x088e7014, 0x088e2000 | **change address; check v2 tuning registers** |
| patches 0060/0063 | touch | Goodix GT9896, I2C-style addr 0x5d over GENI | **Novatek NT36xxx over SPI**: `qupv3_se0_spi` at 0x00880000, CS 0, 10 MHz; reset GPIO 21, IRQ GPIO 22 (phandle 0x17, presumably TLMM; check); swrst-n8 0x3f0fe, spi-rd-fast 0x3f310 | **rewrite** (protocol from Xiaomi's `nt36xxx` driver) |
| patch 0062 | battery / PMIC | PM6150 | PM7250B (`pm7250b_pdphy` etc.) | **change** |
| patch 0059/0061 | panel | 1080x2400 | 1080x2400 | same |

Items not tied to the SoC (AMFI, sandbox, HFS, BearSSL, the launchd tweaks, the root image) should carry over unchanged.

## Steps

1. ✅ **Backed up** (2026-12-06, `backup/`, each one SHA256-checked against the phone): persist, modemst1, modemst2, fsg, fsc, boot, dtbo,
   vbmeta, vbmeta_system, recovery, abl, xbl, tz, devcfg. Taken with LineageOS 24.0 recovery (20261202) started by `fastboot boot`;
   official TWRP 3.5.2 does not work on this firmware. **`userdata` (your own files) is NOT backed up.**
2. ✅ **Device tree**: `dt/live.dtb` / `dt/live.dts`; stock boot unpacked in `dt/stock_boot_unpacked/`. (Originally: Either pull `boot`/`dtbo` in step 1 and run `tools/unpack_bootv2.py` plus `dtc -I dtb -O dts`,
   or extract them from Xiaomi's official V14.0.4.0.SJSEUXM fastboot ROM. Also clone Xiaomi's gauguin kernel source (MiCode `Xiaomi_Kernel_OpenSource`) for the Novatek and USB PHY drivers.)
3. Fill in the table above from the DTS. Fork ios-sweet to `ios-gauguin` and turn the constants into a per-device header.
4. ✅ **Shim boots (2026-12-06).** `DEVICE=gauguin shim/build.sh` (constants in `shim/device.h`, stock DTB in
   `dtb/gauguin/dtb`), then `fastboot boot shim/out/shim-boot.img`: red screen with readable text, so the splash FB at
   0xa0000000 is a8r8g8b8 with stride 1080*4. UFS probe (read-only) all OK: host enabled, link up
   (hcs=0x10f), our UTRL taken; TUR/READ CAPACITY/READ(10) rc=0; LUN0 lastlba=0x01d82bff, 4K blocks (~118 GiB);
   MBR 0xaa55 type 0xee, GPT "EFI PART"; partitions readable, **userdata on LUN0** at LBA 0x2c1000 (~107 GiB, f2fs),
   so the sweet UFS root path should carry over. ABL put the ramdisk at 0xaa3fe000 (lo) - keep payload placement clear of it.
   **CPU probe** (`DEVICE=gauguin PROBE=cpu shim/build.sh`), all pass on 2026-12-06:
   - MMU on with the 16K granule (`tg16=1`, PARange 40-bit); image WB, FB non-cacheable, GIC device; caches give
     ~40x on the FB fill and ~120x on the memory loop.
   - PSCI 1.1, SMCCC 1.1. CPU_ON returns 0 for CPU1-7 and each reports MPIDR 0x81000100..0x81000700.
     (Needed a cache invalidate on the boot core: the secondaries write with the MMU off.)
   - GICv3: GICD_CTLR 0x10 -> 0x12, redistributor at 0x17a60000 awake; virtual timer is INTID 19 (30 IRQs/300 ms at
     10 ms), SGI1 10/10.
   - Known issue: the "reset to bootloader" path (IMEM restart_reason 0x77665500, then PSCI SYSTEM_RESET) boots MIUI
     on gauguin instead of fastboot. Use Power + Volume Down for now.
   Next: step 5 (ADT for gauguin in `tools/mkadt.py`, then an XNU build on Actions).
5. ✅ **XNU boots on gauguin (2026-12-06)**, from RAM, no root, UFS read-only. Kernel from Actions run 47676070861
   (`device=gauguin`, macos-15 / Xcode 16), `mkadt.py --highmem --device gauguin` (RAM 0x1_00000000 +0xfef00000),
   boot-args `debug=0xc serial=3 cpus=1 keepsyms=1 -enable_kprintf_spam -noprogress wdt=-1 sweetusb=0 sweetkeys=0 sweettouch=0`.
   Seen on screen: "iBoot version: sweet-shim", VM bootstrap / zone_init on the high bank, SWEET PRNG/pthread/AMFI,
   platform expert registered (via xiaomi,sweet), AKS/WDT/SURF/HID stand-ins, battery static fallback, and
   "SWEET FB: AppleCLCD 1080x2400 stride 4320 at 0xa0000000 ... presented as 1125x2436".
   The persistent console log (0047) only writes with `ufsrw=1`, so this boot left no log on userdata.
   Note: keys/touch/USB are off by boot-arg because they still use sweet's hardware.
   **Hang:** the last console line is "SWEET FB: AppleCLCD ... presented as 1125x2436", then nothing (no panic drawn,
   console not muted). On sweet the next lines are Skywalk self-tests, lo0, `BSD`, `Waiting on <dict>...`.
   **RAM is not kept across a forced restart on gauguin:** `PROBE=log` (shim/logscan.c, read-only scan of the
   0x1_00000000 bank for the kernel's text and its "Darwin Kernel Version" string) finds nothing after
   Power+VolDown -> fastboot, not even the kernel image. (First version matched its own needles in fastboot's
   download buffer at ~0x19c7de100; needles are now stored XOR'd.)
   **Hang found and fixed:** patch 0082 (`sweethang=N`, dumps every kernel_task thread from a thread call) showed the
   boot thread (tid 101) in `lck_mtx_sleep` on `_max_cpus_initialized`, i.e. `ml_wait_max_cpus()`: no CPU driver had
   called `ml_set_max_cpus()`. The CPU driver (0018) and AppleKeyStore (0038) match `IONameMatch 'qcom,kryo470'`, and the
   gauguin ADT only said `qcom,kryo570`. Fix (mkadt ca0e0ae): CPU compatible `qcom,kryo570|qcom,kryo470|ARM,v8`.
   **Result (2026-12-06 19:49): kernel init complete, waiting for root.** Skywalk self-tests PASSED, `bsd_autoconf:
   calling kminit`, ifnet lo0/gif0/stf0, then `Waiting on <dict>IOProviderClass IOMedia, Content Apple_HFS</dict>` and
   `Failed to write boot-picker-bringup-reason to NVRAM` (expected, no NVRAM). Same point as sweet's 0020 milestone.
   Kernel: Actions run 47686171644 (with 0082), ADT `--highmem --device gauguin`.
6. ✅ **iOS 16.7.16 lock screen on gauguin (2026-12-06).** Root: `tools/mkiosroot.sh` + `sweet-root-tweaks.py` on the
   20H392 IPSW -> 16 GiB journaled HFS+, `fastboot flash userdata` (Android data erased, user-approved).
   Linux `fsck.hfsplus -n` always reports "Volume header needs minor repair" on the fresh journaled volume even after
   `-fy` (same quirk as upstream image v4); the build trusts `-fy` reporting "appears to be OK".
   Boot-args: `debug=0xc serial=3 cpus=6 keepsyms=1 -enable_kprintf_spam -noprogress rd=ufsroot0 unentitled_ios_sim_launch=1
   ignition_level=1 wdt_test=no_user_checkin ufsrw=1 rootrw=1 launchd_unsecure_cache=1 wdt=-1 sweetfb_noconsole=1
   sweetfb_hz=30 sweetusb=0 sweetkeys=0 sweettouch=0` (+ `sweetsample=lsd,SpringBoard,installcoordinationd` on the
   boot that reached the lock screen). `cpus=6`: all six A55 cores come up via PSCI (`6/6 CPUs initialized`).
   - Boot 1 (`cpus=1`, console over the GUI): root mounted (`userdata` LUN 0, 109595 MiB, read-write), ~100 daemons,
     backboardd opens AppleCLCD and swaps frames (the Apple logo), datamigrator runs; kernel text hid the logo.
   - Boot 2 (`cpus=6`, `sweetfb_noconsole=1`): Apple logo only. Samples symbolicated against the SystemOS cryptex's
     dyld cache: SpringBoard blocked in `_LSContextInitCommon` / `__LAUNCH_SERVICES_IS_RESEEDING_ITS_DATABASE_AND_MAY_BLOCK__`
     (first-boot LaunchServices database build by `lsd`); backboardd idle in its run loop.
   - Boot 3: lock screen. The root is writable, so lsd's work from earlier boots carried over: the first boot on a
     fresh root needs ~30+ minutes in total before SpringBoard draws.
   Logs are read with `tools/sweet-log-pull.sh` from Lineage recovery (`fastboot boot`, ADB on); `logs/` stays out of git.
   Expected noise: bluetoothd and fairplayd.H2 relaunch in a loop, driverkitd killed once.
7. ✅ **Touch works in iOS (2026-12-06), patch 0083.** Novatek NT36672C (TDDI) on QUPv3 wrap0 SE0 (0x880000) as
   SPI master: CS0, mode 0, 8-bit, 9.6 MHz (19.2 MHz DFS level 0 / 2), polled FIFO mode; pins gpio0-3 = qup00
   (mux 2,2,1,1), reset gpio21, IRQ gpio22. GCC votes 0x52000 bits 6-10; m_ahb/s_ahb are hardware-gated (HW_CTL),
   so their CLK_OFF bit is not checked.
   - Chip id (page 0x1f600, offset 0x4e after a bootloader reset): `0c 00 00 72 66 03` = Xiaomi trim row
     `0C xx xx 72 66 03` -> **NT36675 register map, hw_crc 2** (EVENT_BUF 0x22d00, BOOT_RDY 0x3f10d, ILM/DLM
     DES 0x3f128/0x3f12c, LEN 0x3f118/0x3f130, golden CRC 0x3f100/0x3f104, BLD_CRC_EN 0x3f30e).
   - No flash: the firmware is uploaded at every start. Xiaomi built it into the stock kernel
     (`CONFIG_EXTRA_FIRMWARE`: `novatek_nt36672c_j17_fw01.bin` Tianma, `fw02.bin` CSOT; this panel, "42 02 0b",
     is CSOT -> fw02 v0x12). Extracted from the stock boot.img kernel through its `.rela.dyn` (built-in firmware
     table pointers are relocations), kept in `research/touch-fw/` (not in git). `mkadt.py --touch-fw FW` puts
     it into ADT `/gauguin-touch` "firmware"; `bsd/dev/gauguin_touch.c` reads it from there.
   - Download as in the vendor hw_crc path: bootloader reset, write ILM/DLM/header in 63 KiB bursts (size+1
     bytes), **skip size-0 reserved partitions** (writing them put 0x00 over ILM byte 0: crc flag 0x05),
     program the two CRC banks, enable BLD CRC, clear 0x60 / write 0x50=0xae, BOOT_RDY=1, wait for state
     0xa0..0xaf. FW info: ver 0x12, 1080x2400 = panel pixels (no scaling).
   - Reports: 65 bytes from EVENT_BUF per rising edge of gpio22, latched by the TLMM (intr_cfg RAW_STATUS_EN,
     rising edge, not routed to the GIC). Blind 8 ms polling read half-updated frames (stray points).
   - Bring-up in the shim first (`PROBE=touch ./build.sh FW.bin`: firmware as the ramdisk, draws touches);
     the XNU driver is the same code. ADT 152 KB with the firmware.
8. **USB works (patch 0090, 2026-12-07).** Boot with `sweetusb=2`; on the PC `tools/sweet-usbnet.sh LOG`
   (sudo; 192.168.7.1 <-> phone 192.168.7.2, live log on udp/5140). Enumerates as "Sweet iOS (USB
   Ethernet)" ~70 s after boot (20 s `sweetusbdelay` + `sweetusbstep` pauses; `sweetusbstep=0` skips them);
   ping ~1-4 ms. Under VMware the device is passed to the VM automatically.
   - GCC (lagoon offsets, patch 0084): GDSC 0x1a004, USB branches on; DWC3 v3.30a left halted by ABL.
   - **Cause of the hang:** USB (SID 0x540) is behind apps_smmu, which is enabled with unmatched
     streams faulting (sCR0 0x00200406, USFCFG). ABL removes USB's SMR on exit, so every USB DMA
     faulted: SoC reset or a stalled controller (0085-0089 narrowed it down; UFS has no `iommus`).
   - **Fix (0090):** a free SMR for SID 0x540 pointing at the last context bank (62) with CBAR =
     S1-translate/S2-bypass and SCTLR.M = 0 (IOVA == PA). The hypervisor mediating the global registers
     turns S2CR "bypass" into "fault" (as Linux arm-smmu-qcom.c describes), so plain bypass does not work.
     Read the TCU (0x15182018) and a TBU first: a first access straight to GR0 hung once.
     SMMU: 71 SMRs, 63 banks, 4 KiB pages, banks at +0x80000.
   - With the bypass, DMA buffers are back in kernel RAM; `sweetusbdma=` still selects ABL's low pages.
   - Probe tools: shim `PROBE=usb` (cmd-db lookup, RSC TCS dump, BCM vote, SMMU regions/walk, bypass).
9. **Keys work (patch 0091, 2026-12-07).** Boot with `sweetkeys=1`. Same SPMI arbiter (0x0c440000) and
   PM6350 PON as sweet (SID 0, PPID 0x008, RT status 0x810: bit 0 power, bit 1 volume-down/RESIN; bit 2
   is set while the USB cable is in, ignored). Volume-up is **PM6350 GPIO2** (DT gpio-keys
   `<&pm6350_gpios 2>`, pull-up, active low): PPID 0x0c1, status 0xc110 bit 0, not sweet's PM6150L 0x4c1.
   Read-only, polled every 20 ms. Verified press/release of all three over the USB live log.
10. **SSH over USB (2026-12-07).** `ssh -i ~/.ssh/id_ed25519_iphone root@192.168.7.2` (boot with `sweetusb=2`,
    then `tools/sweet-usbnet.sh` on the PC right after booting: the PC side loses 192.168.7.1 whenever the
    phone re-enumerates). Key-only root login.
    - Binaries: `.github/workflows/ios-tools.yml` builds dropbear 2024.86, bash 5.2.37 (GNU tarball, GPG
      checked) and toybox 0.8.11 from upstream sources with the iPhoneOS SDK, ad-hoc signed (SWEET AMFI makes
      them platform binaries). iOS fixes: flags in `CC` for configure, `ac_cv_func_getentropy=no` (no
      `sys/random.h` in the iPhoneOS SDK), macOS `sys/disk.h` for toybox, GNU sed. Their libraries
      (libncurses, libiconv, libresolv, libutil, libz) are in the iOS dyld shared cache.
    - Installed with `tools/sweet-ssh-install.py` into a copy of the root: /bin/bash, /bin/sh -> bash (iOS
      had none; root's shell is /bin/sh), /usr/local/sbin/dropbear(multi), /usr/local/bin/toybox (+130 links,
      made on the phone with `for c in $(toybox)`), /etc/shells, /var/root/.ssh/authorized_keys, launchd job
      org.sweet.dropbear (`dropbear -F -E -R -p 22`, KeepAlive) in /System/Library/xpc/launchd.plist.
    - Recovery cannot mount HFS+, so: dd the 16 GiB HFS+ part to the PC (`backup/userdata-hfs-pre-ssh.img`),
      edit a copy (fsck.hfsplus -fy before/after), write back only the changed 4 KiB blocks from recovery
      (8334 blocks in 3422 runs; checked that the phone matched the backup before, read back after).
    - toybox `id` shows a wrong uid number on Darwin (bash `$UID` and `whoami` say 0/root). Clock is 1969.
11. **All 8 cores, A77s at full clock (2026-12-07, patch 0092).** With `cpus=8` the kernel already started all 8 cores
   (patch 0078; ADT has 8 CPU nodes, all `IOCPUState = Running`), but the two A77s added ~4% throughput: nothing
   drives cpufreq-hw (OSM), and ABL leaves the gold domain at LUT index 0 = 300 MHz (silver at index 6 = 1516 MHz).
   Domains from the stock DT: freq-domain0 `0x18323000` (A55 x6), freq-domain1 `0x18325800` (A77 x2); LUT `+0x110`
   (32-byte rows, bits 7:0 x 19.2 MHz), PERF_STATE `+0x920`. Patch 0092 reads both, times a spin loop on every CPU
   (thread_bind) and puts the result in `ioreg -r -c SweetCPU` property `sweet-cpufreq`; `sweetcpufreq=1` writes each
   domain's top index (what the Linux performance governor does). Measured:
   - A55 LUT 300-1804 MHz, A77 LUT 300-2208 MHz. After the write: A55 1804 MHz, A77 2207 MHz (spin loop).
   - bash busy-loop jobs: 8 parallel jobs 9.6 s -> 4.45 s; a job on an A77 finishes ~4.7x sooner than on an A55.
   - Limits: no DVFS/thermal policy (LMh in firmware still caps), and the ADT presents one homogeneous cluster, so
     XNU does not prefer the A77s for single-threaded work (a single job usually lands on an A55).
   Boot-args now: `cpus=8 ... sweetcpufreq=1` (image `shim/out/shim-boot-cpu92max.img`).
12. **Scheduler prefers the A77s (2026-12-07, patches 0093-0094).** Real P/E clusters are out of reach for now: the
   SWEET board config has `MAX_CPU_CLUSTERS 1`, so `__ARM_AMP__` and the Edge scheduler are compiled out, and Edge
   expects Apple's CLPC to drive core recommendations. Instead the SMP scheduler gets a big-core mask,
   `sweetfast=0xc0` (logical cpu6/7; unset = unchanged behaviour, so sweet is unaffected):
   - 0093: `choose_processor` and `machine_choose_processor` take an idle big CPU before the lowest-numbered idle CPU.
   - 0094: a little CPU sheds its ordinary (non-RT, unbound) thread when a big CPU is idle (`csw_check_locked`,
     `thread_select`), and a big CPU going idle IPIs one busy little CPU (`sched_SMT_balance`).
   bash busy-loop timings (A77 2208 MHz, A55 1804 MHz): 1 job 6.0 s (0092) -> 4.5 s (0093) -> **1.1 s** (0094);
   2 jobs 6.7 -> 1.2 s; 6 jobs 4.4 -> 2.8 s; 8 jobs ~4.2 s unchanged.
   Boot-args now: `cpus=8 ... sweetcpufreq=1 sweetfast=0xc0` (image `shim/out/shim-boot-fast94.img`).
13. **Adreno 619 up to the command processor, in the shim (2026-12-13, probes 4a-5i, `PROBE=gpu GPU_ATOS=1`).**
   Bare-metal bring-up in `shim/gpuprobe.c`, with no Linux and no adb (MIUI cannot boot: userdata is iOS). The probe
   reports by PSCI SYSTEM_OFF (ok) or SYSTEM_RESET (fail), and the screen keeps its last frame when the chip dies.
   Firmware is the phone's own (`a619_gmu.bin`, `a630_sqe.fw`, `a615_zap.mdt/.b02` from the vendor dump), embedded
   at build time only. What it took:
   - **GPU SMMU** (0x3d40000, 5 SMRs): SMR writes only stick in the stock probe's order (0x7fff, 0x7fff<<16, ID,
     then ID|VALID); mask bits are not implemented (a mask write is dropped). TCR2 needs SEP_UPSTREAM (7<<15) and
     AS. S2CR bypass is refused (reads back as fault). The secure GPU stream 2 cannot be routed (S2CR stays 000200ff).
   - **GMU** streams 4 *and* 5 (stock DT gmu_user/gmu_kernel), one SMR each: with only 4 matched, the GMU's first
     memory read killed the whole chip. GMU buffers at 0x6000xxxx (0xE0000000+ is the Cortex-M3 system region).
   - **HFI** (legacy, `gpu-quirk-hfi-use-reg`): queue messages are not padded to 4 dwords; the firmware's reader
     (0x2500) advances by the exact size and hits `bkpt #0` on a pad. Then all HFI messages ack (fw 1.11), DCVS and
     OOB GPU_SET ack, CP_SCRATCH reads back.
   - **CP**: GPU stream 0 shares the GMU context bank; CP buffers in one 2 MB block at GPU VA 0x60200000. Minimal
     mainline a6xx init registers, SQE microcode (file minus its first dword), 32 KB ring (NO_UPDATE), SQE_CNTL=1,
     CP_ME_INIT consumed at once.
   - **Zap** (PAS 13) via SCM PIL calls (SMCCC SMC64 std, owner SIP): `is_supported` says 0 but is not needed;
     `init_image` with the whole .mdt; `mem_setup` must point at ordinary normal-world RAM (the DT's
     `pil_gpu_mem` 0x8b715400 fails with rc 0xffcfffba; the stock zap node has no memory-region), size = image span
     0x1000; copy .b02; `auth_and_reset` rc 0. Then CP_SET_SECURE_MODE 0 drops SECVID_TRUST_CNTL to 0.
   - **Result (5i):** CP_MEM_WRITE wrote 0xc0dec0de to memory and a PKT4 wrote 0x5eed5eed to CP_SCRATCH2, no faults.
14. **Adreno 619 CP running in the kernel (2026-12-13, patch 0096).** `bsd/dev/gauguin_gpu.c` runs the step-13
   sequence in a kernel thread, structured after flame's `sweet_gpu.c`. Firmware comes from the ADT node `/gauguin-gpu`
   (`mkadt.py --gpu-fw research/vendor/x/firmware`, local ADT only). GMU/GPU memory is the shim's low-bank 0xf0000000
   area (not kernel-managed), mapped as device memory. Boot-arg `sweetgpu=N` starts it N s after init (off without it).
   Live log, image `shim/out/shim-boot-gpu96c.img` (fast94 boot-args + `sweetgpu=90`): bw vote, CX on, SMRs
   0x80000004/0x80000005, GMU booted in 1 ms, HFI up, GX on, zap loaded, secure mode off, CP test mem 0xc0dec0de
   scratch2 0x5eed5eed, **bring-up done in 257 ms**; iOS keeps running.
   - 2 MB `ml_io_map` windows (flame's size) panicked in `kmem_alloc` (KERN_NO_SPACE) at this point of the boot:
     64 KB windows.
   - rptr == wptr means fetched, not executed: wait for the CP's writes (the shim's screen output hid this).
15. **GPU command submission for user space (2026-12-13, patch 0097).** `GauguinGPU` (IOResources, `sweetgpu=N`)
   serves the NativeAdreno ABI v1 that Turnip's darwin backend speaks (IOServiceOpen type 0x4147 or 2, a trimmed port
   of flame's SweetAccelerator v2 client). The GMU/GPU context bank is 39-bit now (T0SZ 25); each client gets a 1 GB
   window from 4 GB up (msm's 4GB_VA range for the a619), L3 tables from a 2 MB arena at 0xf0200000; buffers come
   from unmanaged low-bank RAM 0xd0000000-0xf0000000 (write-combined for the CPU). Submits use flame's wrapping with a
   CACHE_FLUSH_TS fence at CPMEM+0x40000; UBWC 2.0 / hbb 14 as msm programs it for sm7225. Device info: chip
   0x06010900, GMEM 512 KB at 0x100000.
   - **Result:** `tools/gpu/gputest` (workflow gpu-test) over SSH: CPU read-back through two WC mappings (at once and
     200 ms later), GPU CP_MEM_WRITE into a buffer (fence in 85 us), 2000 submits through the wrapping ring (10 us
     each, all values right), the always-on timestamp, buffer free, repeat runs reusing the window, and a
     CP_MEM_WRITE into an imported malloc'd buffer (`gputest import`, EL0 dc civac works): ALL PASS, faults 0.
   - Not yet: hang/fault recovery (a stuck fence only logs the CP and SMMU state), CP_PROTECT registers.
16. **Turnip (Mesa Vulkan) on the A619 (2026-12-14).** Workflow `turnip` builds `libvulkan_freedreno.dylib` from Mesa
   85fda3b3 plus UniXNU 6c56ecec's darwin-backend patches (fetched by commit, sha256-checked, not vendored) and
   `tools/turnip/vktest`; both go to `/var/local/lib` and `/var/root`, and vktest sets `TU_DARWIN_SERVICE=GauguinGPU`.
   Two kernel fixes in 0097 were needed: the tunnel method 0xffffffff (Turnip's selector probe) must succeed, and
   every GPU block needs 64-bit addressing (msm sets all twelve `*_ADDR_MODE_CNTL`; with only CP/UCHE/TSB the
   2D/3D/shader blocks dropped the high bits of the 4 GB+ client addresses: fill all wrong, compute hung in HLSQ/SP).
   - **Result:** vktest over SSH, ALL PASS: device "Turnip Adreno (TM) 619", Vulkan 1.3; empty submit 0.056 ms
     round trip; 1 MB fill+copy right (1.6 ms); a compute shader compiled on the phone (5.5 ms) writes 65536 right
     values; a 256x256 triangle draw with the pipeline compiled on the phone renders right (red centre, blue clear).
     No fence timeouts or SMMU faults in the kernel log.
17. **Metal on the GPU: backboardd through metal2vulkan (2026-12-15, patches 0098-0108).** Workflow `metal2`
   builds `SweetMetal2.bundle` (flame's phone/metal2 + metal2vulkan 720ef1ce, fetched by commit, sha256-checked)
   against the latest `turnip` artifact; it goes to `/System/Library/Extensions`, Turnip to `/var/local/lib`.
   Boot-arg `sweetmtl=2` publishes `GauguinAccelerator` (IOAcceleratorES, MetalPluginName SweetMetal2, 0098), so
   Metal.framework loads the bundle: Metal -> NativeBridgeMetalFrontend -> metal2vulkan -> Turnip -> GauguinGPU.
   Only backboardd gets a device unless `/var/local/mtl2-clients` lists more. Phone files: `/var/local/mtl2.log`
   (666), `/var/local/m2v-cache` (777), `/var/local/mtl2-tu-debug` (TU_DEBUG, now `nolrz,noubwc,sysmem`),
   `/var/local/mtl2-env`, `/var/local/mtl2-telemetry` (touch: frontend counters every 10 s, per-buffer render
   passes / draws / commit-to-complete). `sweetgpu=5` brings the GPU up early enough for backboardd's first open.
   - **Display path (SweetFramebuffer):** 0099 cleans the CPU cache of a GPU-written surface before the panel copy;
     0106 a present thread copies the newest swapped frame once its GPU fence lands (the swap does not wait);
     0107 IOSurface use count: iOS 16.7 `IOSurfaceClientIsInUse` reads the u64 at +0x18 of the surface's shared
     state page (+0xc is the seed), so the display holds +1 from swap until copied, else CoreAnimation draws into
     a buffer not yet shown (layers vanish for a frame); 0108 backpressure: a swap waits while a frame is still
     queued (backboardd one frame ahead), and the copy waits up to 1 s for the GPU (a capped wait copied frames
     half drawn). `sweetfbsync=1` = copy inside the swap call (0102, slow but simplest).
   - **GPU clock / bandwidth:** 0101 DCVS vote level 5 (650 MHz, `sweetgpufreq=1..7`; level 1 was 253 MHz); 0104
     measures it (perfcounter vs always-on: 649-650 MHz) and logs it every 5 s with the FB stats; 0105 DDR vote
     level 12 (`sweetgpubw=1..12`): level 6 left frames memory-bound (50-100 ms GPU, panel copy 7-10 ms ->
     5-40 ms, 3 ms). 0106 also skips empty IBs (Turnip sysmem passes) instead of refusing the submit, which made
     Turnip report DeviceLost and froze the screen.
   - **Result (mtl108, sysmem):** home screen, apps and animations on the GPU, no glitches, 21-23 frames/s while
     swiping (7-12 with the copy in the swap call), no GPU hang with `nolrz,noubwc`. UBWC hangs the GPU (CP, VBIF,
     CCU, LRZ, UCHE busy, no fault; registers match msm), LRZ hung once in three boots: both off for now.
   - **Toward 60 fps (0109 + metal2 frontend patch, untested batch):** where a frame went at 22 fps: GPU 15-35 ms
     for 8-15 render passes / 8-17 Mpx (an idle 2.7 Mpx frame takes ~5.5 ms, ~0.5 Gpx/s in sysmem), panel copy
     5-6 ms on the present thread (in parallel). Changes: DCVS default level 7 (850 MHz, RPMh level 416, stock
     speed-bin 0; `sweetgpufreq=5` = the tested 650 MHz, image `mtl109safe`); fence waits poll 20 us only for the
     first 0.2 ms, then 100/250 us (delay() sleeps on a timer here, so 20 us polls of a frame-long wait were
     interrupts and context switches); the vsync timer re-arms from fixed 16.667 ms deadlines (was ~57 ticks/s);
     each submit stamps CP_ALWAYS_ON_COUNTER before and after its IBs, and the 5 s FB line adds `gpu busy N ms of
     M (P%), S submits, U us each`. Frontend (`tools/metal2/frontend-patches/0001`): surfaces whose IOSurface seed
     has not changed since their last clean are not cleaned again (every 64th use is), `SWEET_FLUSH_ALL=1` in
     `/var/local/mtl2-env` restores cleaning all; telemetry `J surface cache ... skip=`. Installed as the
     bundle's SweetMetal2 only, keeping the phone's Turnip; the previous bundle is `/var/local/SweetMetal2.bundle.mtl108`.
     Biggest remaining lever is the frame's pixel count: Reduce Transparency (Settings > Accessibility > Display &
     Text Size) removes the blur passes.
   - **Result (mtl109 / mtl109safe, 2026-12-16):** level 7 (850 MHz) leaves the GPU core unclocked: CP0 reads 0 MHz
     although the GMU acks the vote, Turnip's device creation fails (VK_ERROR_INITIALIZATION_FAILED), backboardd
     draws on the CPU; 0110 puts the default back to level 5. At 650 MHz (`sweetgpufreq=5`): vsync 60.0/s (was
     ~57), frontend skips ~98% of surface cleans (2037 skipped, 39 done). While swiping: 20-30 swaps/s, GPU busy
     72-96% of each 5 s window, 15-26 ms GPU per submit, present waits 15-40 ms: the GPU itself is the limit;
     60 fps needs ~3x less GPU time per frame (fewer pixels: blur passes) or a working higher clock.
   - **0111-0112 and one unattended benchmark boot (mtl112bench, 2026-12-16):** bring-up at level 5, then
     `clock_ladder()` tries the target (`sweetgpufreq`, default 7) downwards with a CP test and a clock
     measurement: L7 = GMU acks, core clock stops (0 MHz, CP stalls; it recovers at L5); **L6 (800 MHz) passes**
     and is what the GPU runs at now. Hang watchdog (`sweetgpuhang`, 2 s; SQE halt, RBBM_SW_RESET, CP restart
     with zap resume, queued fences completed): never triggered. `sweetswipe=60` (0112) plays 8 home-screen
     swipes per minute through the touch path; `/var/local/mtl2-tu-debug` was switched between them
     (backboardd restarts). GPU cost per pixel (frontend K lines, ctc/kpx, 800 MHz, relative to
     `nolrz,noubwc,sysmem` = 1.00, two runs 7.9/7.6): GMEM `nolrz,noubwc` 1.15, LRZ `noubwc,sysmem` 0.85,
     **UBWC `nolrz,sysmem` 0.75 (two runs)**, UBWC+LRZ `sysmem` 0.78, GMEM variants with UBWC worse than
     sysmem. No GPU hang in ~45 min with UBWC (with or without LRZ): the earlier UBWC hang did not come back.
     The phone keeps `nolrz,sysmem`. Raw swaps/s per burst swing 13-37 with what the swipes land on (lock
     screen, home page, widgets page: blur), so per-pixel cost is the comparison. 800 MHz did not cut frame
     time in proportion: memory-bound (all GPU mappings are 4K pages, non-cacheable; Turnip aligns iovas to
     16K, so 64K contiguous-hint mappings need a Turnip change). Images: `mtl112` (everyday), `mtl112bench`
     (+ sweetswipe=60), `mtl112safe` (sweetgpufreq=5, no ladder).
   - **Heat (2026-12-16) and 0113 `gauguin_power.c` (untested):** after the benchmark boot the board area was very
     hot: CPUs pinned at the top LUT index (`sweetcpufreq=1`), GPU at 800 MHz and DDR vote 12 even when idle, no
     temperature reading or throttling (stock trips are junction limits, 110-125 C; Android's skin control is a
     userspace daemon). 0113 adds one 50 ms thread: TSENS v2 (stock DT `tsens24xx`: tsens0 TM 0xc263000, cpu
     s1-s12, gpu s13-s14; tsens1 TM 0xc265000, ddr s3), stages from `sweettherm` (68 C) every 8 C with 4 C
     hysteresis capping GPU level 7/5/4/3/1 and CPUs none/A77 1.9/1.5/1.1/0.7 GHz; GPU parks at level 1 and DDR
     vote `sweetgpuidlebw` (3) after 100 ms without work, the next submit restores it before queueing; CPUs at the
     top while the GPU draws (and 1 s after) or a CPU is >= 60% busy, else ~1.1 GHz. Log: `SWEET POWER:` every
     5 s. Off switches: `sweetpower=0`, `sweetgpugov=0`, `sweetcpugov=0`. Images `mtl113`, `mtl113bench`,
     `mtl113safe` (sweetpower=0 sweetgpufreq=5).
   - **mtl113 result (2026-12-16):** TSENS reads sane values; GPU parks at level 1 / DDR 3 when idle and returns
     to 800 MHz on the next submit, dozens of switches, 0 recoveries. The remaining idle heat was not clocks:
     `vmd` (Visual Voicemail; no modem here) spins a core at ~92% from boot, plus ~32% in launchd, keeping the
     A77s at 2.2 GHz. Paused it: idle 50-55 C -> 36-37 C, A77s at 1.0 GHz; a swipe peaks ~58 C and is back
     under 40 C in 5 s. Throttling (68 C) not reached since boot. Kept off across reboots by adding
     `com.apple.voicemail.vmd` = true to `/private/var/db/com.apple.xpc.launchd/disabled.plist` (no launchctl on
     the image; original saved as `disabled.plist.before-vmd` on the phone).
   - **Reflash after a wipe (2026-12-18):** userdata flashed from `backup/userdata-hfs-ssh.img` (7 Dec, has SSH;
     fsck.hfsplus -fy on a copy, img2simg, `fastboot flash -S 512M userdata`, 25 chunks, ABL hangs after, user
     re-enters fastboot by hand). Then over SSH: new dropbear host key (replace the known_hosts entry); toybox
     links again (`./toybox ln -s`, 129); `SweetMetal2.bundle` (m2-109, sha256 checked) to
     /System/Library/Extensions and its Turnip to /var/local/lib; /var/local/mtl2.log (666), m2v-cache (777),
     mtl2-telemetry, mtl2-tu-debug; vmd in disabled.plist. The phone's earlier Turnip is lost, and the m2-109
     Turnip refuses UBWC imports (`VK_ERROR_INVALID_DRM_FORMAT_MODIFIER_PLANE_LAYOUT_EXT`, 0 submits, black
     screen), so mtl2-tu-debug is `nolrz,noubwc,sysmem` until that Turnip is fixed (UBWC was -25% per pixel).
18. **Next:** UBWC hang (would cut GPU memory traffic); CPU side of a frame (CoreAnimation + translation, now the
   limit); widgets (chronod / RenderBox not on Metal); GPU recovery and CP_PROTECT; display power, battery; later
   DVFS/thermal policy (the GPU clock and DDR vote are fixed at maximum-ish levels).
18. **Wi-Fi, step 1 (2026-12-18, untested): ios-flame's wland on gauguin.** ios-flame (Pixel 4, same WCN3990, MIT)
   runs Wi-Fi from userland (`phone/wifi`: modem PAS boot, SMP2P, GLINK/QRTR, rmtfs, TFTP, pd-mapper, WLFW, ath10k
   snoc radio, WPA2-PSK, DHCP) and later shows it in Settings (their 0123: en0 + Apple80211 for wifid). Ported:
   - Kernel 0114: their `/dev/pmem` (sweet_pmem.c from 0094 + 0102: physical memory, SCM, RPMh votes) and
     sweet_rpmh.c update; sweet_rpmh starts at ACTIVE TCS1 because gauguin_gpu.c votes DDR on TCS0 itself.
   - wland: workflow `wland` builds phone/wifi at 745c4341 + `tools/wifi/0001-wland-gauguin.patch` (soc.h).
     gauguin vs flame, all from the stock DT: SMEM 0x80900000 (0x86000000); modem 0x8b800000 +0xf800000
     (0x8dc00000 +0xb400000); MSA 0x8b500000 +0x200000 (0x8bc00000 +0x100000); WLAN SMMU stream 0x20/0x1 (0x640);
     doorbells through the IPCC (0x408000, SEND_ID +0xc = client<<16|signal: AOP 0/0, modem GLINK 2/0, SMP2P 2/2)
     instead of APCS IPC bits 0/12/14; supplies ldoa4 0.8 V, ldoa7 1.8 V, ldoe2 1.304 V, ldoe10/ldoe11 3.304 V
     (flame ldoa1/a7/c2/c11); rfclka2 and the QDSS QMP clock tried but not required; radio rings 0xc8000000 +16 MB
     and rmtfs 0xc9001000 +0x280000 in low RAM XNU does not manage (XNU is in the high bank); board file
     `bdwlan.bNN` by board id, else `bdwlan.bin`. Same on both: Wi-Fi block 0x18800000, apps SMMU 0x15000000,
     QMP 0xc300000, cmd-db, TCSR mutex 0x1f40000 lock 3, SMP2P items 435/428, PAS id 4.
   - Firmware (phone only, never git): the modem partition's modem.mdt/.bNN, wlanmdsp.mbn, modemuw.jsn,
     modemr.jsn, bdwlan.* -> /var/local/fw/modem; backup/modemst1, modemst2, fsg, fsc -> /var/local/fw/rmtfs.
     The modem partition is read once from OrangeFox recovery (`fastboot boot recovery/recovery.img`, adb dd).
   - **First run (2026-12-18, wifi114):** kernel 0114 `/dev/pmem` works: SMEM `$TOC` at 0x80aff000, 5 partitions
     (apps-modem hosts 0-1 at 0x809fb000, empty before the modem boots), cmd-db at 0x80860000. Firmware from the
     modem partition (FAT16, 4 KiB sectors; 324 files in /image, board files bdwlan.bNN/.1NN/.bin) is in
     /var/local/fw/modem; modem, dsp and bluetooth partitions copied to backup/ (sha256 matched on the phone).
     `wland up` then blocked on its first access, the apps SMMU (0x15000000 sCR0/ID0): state R, no CPU time,
     and it holds the pmem lock, so only a reboot clears it. flame reads that SMMU fine on sm8150; on lagoon it
     stalls (owner: the hypervisor, or an unvoted bus/clock - open). Next: `wland boot` (power, SMP2P, modem
     PAS boot, no SMMU access) to test the modem side on its own.
   - Workflow gotchas: the self-hosted runner keeps src/ and out/ between runs; `git apply` inside phone/wifi
     skipped every path silently (the first three builds were unpatched Pixel 4 code; it failed at the SMEM
     check before touching hardware). Now applied from the root with --directory and checked.
   - **Second run (2026-12-18): Wi-Fi firmware in mission mode.** `wlan-power` (5 rails ok; rfclka2 absent in
     cmd-db, non-fatal), `smp2p-init`, `boot` (cx/mss level 6, PAS init/mem-setup/auth all 0, 86.8 MB segments,
     modem ready in 100 ms), then `WLAND_NO_RADIO=1 wland net 90`: GLINK + IPCRTR up, rmtfs served modemst1/2,
     tftp served wlanmdsp.mbn from /readonly/firmware/image, WLFW at 0:69: MSA ready, chip 0x4320 (WCN3990)
     fw WLAN.HL.3.3.1.c11-00019, board id 0 so bdwlan.bin (26328 bytes) sent, cal ok, FW READY, mission mode.
     Log: wl-net-mission.log (scratchpad, not in git).
   - Apps SMMU read still stalls. Stock DT: apps-smmu `qcom,skip-init`, bus vote gemnoc (0xa1) ->
     qhs_imem_cfg (0x273), i.e. BCMs SN10 + CN0. The kernel refused BCM votes (EINVAL): xnu 0115 takes
     flame 0120's BCM support. Next: vote CN0/SN10, retry `peek 0x15000000`.
   - **wifi115:** BCM votes CN0/SN10 accepted (0), `peek 0x15000000` still stalls, so not a bus vote. Mainline
     sm6350 apps_smmu has no clocks/power-domains/interconnects, Linux reads it from EL1. The stall freezes a
     whole core: threads queued on it hang too (an ssh `chmod` sat in state U), so reboot soon after one.
     /dev/pmem reads use `ldr w, [x, x, lsl #2]` (hyp-emulatable), but writes compile to post-index
     `str w, [x], #4` (ISV=0, a hypervisor cannot emulate it): fix before writing any trapped region.
     Next test: `WLAND_SMMU_ASSUME=1` skips the SMMU and trusts the boot-time setup (UFS 0x80 and USB 0x540
     DMA already work through it).
   - **Resets (2026-12-19):** with `WLAND_SMMU_ASSUME=1`, wifi115 hard-reset (no panic) right after
     `ce: host memory c8000000..c80a5000`, i.e. at the first copy-engine write (0x18a4c004), after mission mode.
     wifi116 (0116: explicit single-register ldr/str in /dev/pmem) reset earlier, after the cx/mss votes and
     before the modem metadata alloc, a stage that had passed 3 times on 0114/0115. Stream wland's output over
     ssh (stdout is unbuffered): the on-phone log is lost in a reset, and a chmod done just before a reset was
     lost too. Next: wifi115 + the CE-probe wland, to tell a 0116 regression from an unrelated reset.
   - **The reset is the first copy-engine DMA (wifi115, wland 33ac324b):** every CE register write passes
     (RRI address, RRI updates on all 12 CEs, all ring bases/sizes, CE1's rx descriptors and DR_WR_IDX).
     The rri page, pre-filled with a5a5a5a5, is never overwritten. The phone resets within 300 ms of CE1
     (target->host HTC) getting rx buffers, i.e. when the firmware sends its first message (HTC ready) and
     the CE writes it to 0xc80xxxxx through apps-SMMU stream 0x20, which nothing has set up. So the radio
     needs that stream programmed (stock: icnss `iommus = <&apps_smmu 0x20 0x1>`, IOVA pool 0xa0000000+256M,
     `smmu_iova_ipa` 0xb0000000), and EL1 reads of the apps SMMU stall. That is the blocker now.
   - **Which part of the apps SMMU stalls (wifi115, 2026-12-19):** TCU 0x15182000 reads (0s), anoc_1 TBU
     0x15185000 reads (0x80102000), context bank 0 at 0x15080000 reads (SCTLR 0xe0, ACTLR 3: ABL's setup),
     GR1 0x15001000 stalls, GR0 stalls. So only the global spaces are cut off, the pattern of a hypervisor
     that maps the context banks to the OS and traps GR0/GR1. Linux reads GR0 with `ldr w, [x]`; 0115's
     /dev/pmem reads with `ldr w, [x, x, lsl #2]`. 0116 uses the Linux form and has not been tried on GR0:
     next test.
   - **Radio up (wifi116, 2026-12-19):** with 0116's plain `ldr w, [x]` the apps SMMU global space reads
     (ID0 4c017e47: 71 SMRs; ID1 6000003f: 63 CBs, 4 KiB pages x 128; sCR0 00220406). The hypervisor
     emulates GR0/GR1 but stalls on 0114/0115's register-offset load. `wland smmu`: WLAN 0x20/0x1 -> CB4 via
     SMR5 (S1 bypass, as ABL's banks). Then `wland up`: CE DMA works, HTC READY, HTT/WMI services, WMI READY
     (fw MAC 02:50:49:58:45:4c), 3 passive scans ran, phone stayed up. HTT sends failed (my a5a5 index
     pattern made CE4 look full), 0 frames heard. 0116's earlier freeze in the modem stage did not recur.
   - **Step 1 done: Wi-Fi scans (wifi116 + wland e1d99e56, 2026-12-19).** Sequence: `wland smmu` (WLAN
     0x20/0x1 -> CB4 via SMR5), then `wland up 150`: modem, WLFW mission mode, CE/HTC/WMI ready, HTT
     version conf + rx ring cfg ok, 3 passive scans on 37 channels: 44 / 51 / 56 networks, 154 frames heard.
     No resets in 150 s. Needs kernel 0116 (plain MMIO loads/stores in /dev/pmem). Network names are not
     recorded here (neighbours'). Next: join (the user writes /var/local/wlan.conf, ssid=/psk=, on the
     phone only), then ipnet/DHCP, then Settings integration (flame 0123/0124 + ADT wlan node).
   - **Internet over Wi-Fi (wifi116, 2026-12-19).** With the user's /var/local/wlan.conf (written by the user
     on the phone, mode 600): scan, join (auth 0, assoc 0, WPA2 4-way handshake), DHCP lease on utun3,
     `/var/local/bin/netsvc` publishes it to configd. flame's `nettest`: DNS 57 ms, TCP :80 56 ms, HTTPS 200
     from Apple's success page. Wi-Fi tx counter 6 -> 695 across the test, so it went over the radio.
     Reconnect works: a drop (SIGUSR1 = "drop the link", not stats) rescanned, rejoined in 8 s, renewed.
     netsvc/nettest now come from the wland workflow (same pinned flame commit). Run as:
     `wland smmu; wland up 0` after each boot, on kernel 0116. Next: start it at boot (launchd), then
     Settings -> Wi-Fi (flame 0123/0124: en0 + Apple80211 for wifid, ADT wlan node).
   - **Settings Wi-Fi, prepared (2026-12-19):** xnu 0117 = ios-flame 0123 (en0, Apple80211 for wifid,
     /dev/wlan bridge, IOKit quiesce, keystore wrap/unwrap) + 0124 (joined-network record, surf10 for
     WebContent); only the build lists and the init call needed hand edits. ADT: shim/out/gauguin-wlan.adt =
     gauguin-gpu.adt + /arm-io/wlan (phandle 26) + /chosen mac-address-{wifi0,bluetooth0,ethernet0}
     (02:50:49:58:45:4c/4d/4e; mkadt.py does the same for --device gauguin). Image: shim-boot-wifi117.img.
     wland (already built with flame's bridge.c) uses /dev/wlan when it exists: no utun/ipnet, iOS runs DHCP
     on en0. configd's preferences.plist on the phone holds host names only (as flame's did): flame moved it
     aside so configd made a Wi-Fi service for en0. Not done yet (needs the user's OK). Untested.
   - **wifi117 first boot (2026-12-19):** launchd starts wifid (the ADT wlan node), /dev/wlan exists, wland
     opens it ("en0 and wifid"), sends HELLO after scan 1, the kernel makes en0, wland joins via wlan.conf
     ("bridge: link up"), background scans feed wifid (52 networks). The user confirmed Settings -> Wi-Fi
     lists networks. en0 had no IPv4: configd's preferences.plist (192 bytes, host names only) had no
     network services. With the user's OK: copied to /var/local/sc-preferences.plist.bak, renamed to
     preferences.plist.pre-wifi, configd restarted -> new 810-byte default preferences with a Wi-Fi service
     for en0 (NetworkInterfaces.plist already named en0 "Wi-Fi"). DHCP on en0 not yet seen: wland was tied
     to the ssh session and stopped with it; the next boot tests it. Run wland detached (nohup/launchd).
   - **wifi117 second boot: storage froze (2026-12-19).** UFS write/read commands (0x2a/0x28) time out
     (54 times) starting during wland's modem/WLFW stage, before en0; ssh then hangs, ping still answers. This
     boot differed from the good one in two ways: wland ran detached with WLAND_VERBOSE=1 writing its log to
     /var/local/wl.log on UFS (before: streamed over ssh), and configd had its new Wi-Fi service (which only
     acts once en0 exists). Cause not known. Next boot: stream wland over ssh again, not verbose, no log file.
   - **Third wifi117 boot: UFS timeouts again (69), with wland streamed over ssh (no log file), so not the
     log.** First timeout ~1 min after the modem started (after rmtfs's hyp_assign), no en0/station activity
     logged before it; backboardd then crashed on a failed read (spinner stops). UFS timeouts per boot log:
     0 in all 12 Wi-Fi boots on 0114-0116 and in the first 0117 boot; 79 and 69 in the two 0117 boots after
     configd got its Wi-Fi service. Next: boot 0117 with Wi-Fi off for 5 min (configd change in place).
   - **Fourth wifi117 boot (2026-12-19): iOS's own Wi-Fi works.** Wi-Fi off for 5.5 min first: 0 UFS
     timeouts (configd's change alone is fine). Then `wland smmu; wland up 1200` streamed over ssh: bridge,
     HELLO, en0, join via wlan.conf, and configd's own Wi-Fi service (72E673F2-...) ran DHCP on en0:
     PrimaryInterface en0, 192.168.11.177/24, router + DNS from the AP, search domain home.local. nettest over
     it: DNS 44 ms, TCP 54 ms, HTTPS 200. 0 UFS timeouts at that point, so the two frozen boots are not
     explained yet (both froze ~1 min after the modem start). wifid used 13.8 s CPU in 5 idle minutes.
   - **The user confirmed (2026-12-19): the status bar shows Wi-Fi and Settings -> Wi-Fi shows the network
     connected.** Remaining: start wland at boot (launchd job, detached from ssh), let wifid store the network
     itself (pick it once in Settings), find the cause of the two frozen boots (UFS timeouts).
   - **Wi-Fi at boot (2026-12-19):** launchd job org.sweet.wland (`/usr/local/bin/wland auto`, root,
     RunAtLoad, no KeepAlive, `_LimitLoadToDeviceTree = wlan` like wifid) added to the phone's
     /System/Library/xpc/launchd.plist with tools/launchd-add-wland.py (original kept on the phone as
     launchd.plist.pre-wland; the kernel's launchd_unsecure_cache=1 skips the .sig). `wland auto` = flame's
     boot mode: once per boot, jetsam limit 2048 MB, log /var/local/wland.log (+ .prev), off with
     /var/local/wland.off or sweetwifi=0. Only with the wifi117 ADT. Not yet tested by a reboot.
   - **Wi-Fi at boot works (2026-12-19, fifth wifi117 boot):** nobody started wland; launchd ran
     `wland auto` (pid 71) at boot, SMMU stream set, modem up, WLFW mission mode, en0, joined ~34 s after
     wland started, iOS DHCP on en0, nettest HTTPS 200. 0 UFS timeouts.

### Vibration (2026-12-19)
   - **Hardware:** Awinic AW8624 LRA driver at I2C 0x5a on QUPv3 wrap1 SE4 (qupv3_se10_i2c, 0x990000; gpio4/5
     qup14 func 1, pull-up; 400 kHz), reset gpio49, IRQ gpio53 (unused). The DT's pm7250b LDO vibrator is not
     the motor. flame has no vibration work.
   - **xnu 0118 (bsd/dev/gauguin_haptic.c, boot-arg sweetvib=1):** GCC votes for wrap1 + S4 (DFS level 0 =
     XO), GENI I2C in polled FIFO mode (SE10 firmware is I2C with a FIFO; the DT's "qcom,shared" did not
     block it), AW8624 reset + ID 0x24 + Xiaomi's init, then CONT mode (resonance tracking, no waveform RAM,
     no vendor firmware) with the DT's f0 205.0 Hz, drive levels 0x6a/0x9b. `/dev/vib`: write milliseconds
     (1..3000). sweetvibtest=N buzzes once 20 s after start.
   - First boot panicked (data abort at TLMM+0x31004): the TLMM mapping (0x17000, from touch) did not reach
     gpio49; now 0x32000.
   - **Works (vib118b):** the user felt the boot buzz and both test buzzes; `echo 200 > /dev/vib` and `echo 600 > /dev/vib`:
     GLB_STATE 0x6 (CONT) while on, SYSST 0x10, motor stopped ~22 ms after GO off.
   - iOS's own haptics are rendered as audio to a Taptic Engine output (AudioToolbox system sound renderer,
     AppleHapticsSupport / AppleSPUHapticsAudioDriver in the cache), so wiring iOS to /dev/vib is audio work.
   - **How iOS 16 vibrates (research, 2026-12-19, strings in the phone's dyld cache):**
     - "Has a vibrator" is a MobileGestalt answer from the device tree: an IOService named `vibrator` or
       `audio-actuator*` (libMobileGestalt, next to `maggie-arc`). The ADT has neither, and mediaserverd's
       system sound server says "Device will not vibe as vibrator is not initialized (or not available)".
     - Playing: SystemSoundServer (mediaserverd) -> vibe engine (HapticSynth AU, libVibeSynthEngine) renders
       `*_Haptic.caf` / vibe patterns into the audio graph's haptic output (`kMEStreamType_HapticOutput`,
       AQHapticOutputNode); CoreHaptics/AVHapticServer use the same path.
     - The HAL gets devices from kernel `IOAudio2Device` drivers (Apple's private user-client protocol,
       HALS_IOA2UCDevice) or from AudioServerPlugIn bundles in /System/Library/Audio/Plug-Ins/HAL (documented
       API; the phone has e.g. AppleUSBAudio.driver). A plug-in whose output stream feeds the AW8624's RTP
       (sample streaming) mode is the practical route.
     - Not yet known: how the routing layer picks the haptic output device/stream. Next experiment: ADT node
       `vibrator` + `sweetiolog=mediaserverd` (patch 0049 IOKit trace) to see what mediaserverd looks up.
   - **Trace boot (vibadt, 2026-12-19):** with /arm-io/vibrator in the ADT, mediaserverd's MobileGestalt finds
     it (`IONameMatch vibrator -> IOPlatformDevice`); it also reads `IODeviceTree:/product/audio` (absent) and
     waits for `IOAudio2Device`, `AppleAOPAudioController` and DriverKit audio (IOUserAudioDriverUserClient).
     The boot then hit the UFS freeze (25 timeouts) about a minute after `wland auto` started the modem:
     3 of the 6 boots that started the modem froze this way (cause unknown; XNU's RAM is in the high bank, so
     rmtfs/pool memory is not shared with it). Next trace boot uses `sweetwifi=0`.
   - **vibadt2 (Wi-Fi off, 0 UFS timeouts):** Settings had cached "no vibrator" in MobileGestalt's answer cache
     (systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist); with the user's
     OK it was moved aside (`.plist.pre-vib` next to it + /var/local/MobileGestalt.plist.pre-vib). Then Settings
     and mediaserverd match `vibrator` live, the Ringtone screen lists vibration patterns (menu still named
     "Sounds", not "Sounds & Haptics"), and both also look up `IODeviceTree:/product/haptics` (absent).
     Tapping a pattern made mediaserverd do no new audio/haptic lookups: the vibe engine has no output device.
     The trace shows paths and matches, not property reads, so what /product/haptics and /product/audio must
     contain is still unknown.
   - **prop119 (xnu 0119: trace logs property reads; ADT + empty /product/haptics and /product/audio):**
     MobileGestalt (in mediaserverd and Settings) finds both nodes and reads only `IORegistryEntryPropertyKeys`
     from each, i.e. it copies every property into a dictionary and checks the keys in userland, where the
     kernel trace cannot see them. Empty nodes change nothing: the menu is still "Sounds", and a Ringtone
     pattern tap makes no new lookups. The second MobileGestalt cache was moved aside with the user's OK
     (`.plist.pre-haptics` + /var/local copy). Next: find the key names in libMobileGestalt / Settings code
     (needs a disassembler on the dyld cache), or find a real iPhone's /product/haptics contents.
   - **What MobileGestalt reads from /product/haptics** (libMobileGestalt in dyld subcache .09, string table
     in .27.dylddata; read with tools/dsc.py + tools/dsc-dis.py over aarch64 objdump). Property names are
     obfuscated the same way as MG keys, base64(md5("MGCopyAnswer" + name))[:22], and matched against the
     node's key list in userland (hence the lone `IORegistryEntryPropertyKeys` read in the trace).
     | hash | name | read as |
     |---|---|---|
     | XKpK5v7PGzbe7igjloNBpQ | closed-loop | data, nonzero = true |
     | OtnrTIhWBtyPo45BcApMTw | supports-3rd-party-haptics | present = true |
     | (plain) | pre-warm-disabled | present = true (only for one device class) |
     | Mif7940cFpfaXIAHwkYgHQ | unknown (not in the iPhone X tree) | 1–4 byte number |
     The iPhone X tree (research/ipsw-x/d22ap.adt, not in git) has `closed-loop` = 1 and
     `supports-3rd-party-haptics` = 1, and `/product/audio` with `wireless-splitter` and
     `supports-always-listening`. Its haptic actuator is an audio device: `/arm-io/mca5/mca5a/audio-haptic`
     (compatible `audio-data,actuator`, an I2S data source named "Actuator", 48 kHz), plus
     `/arm-io/haptics-support-interface` (calibration from syscfg TCal/PSCl). That confirms the plan: the
     vibe engine needs a haptic audio output, which here would be an AudioServerPlugIn streaming to the AW8624.
   - **hap119 (ADT gauguin-vib3: /product/haptics closed-loop = 1, supports-3rd-party-haptics = 1):**
     MobileGestalt rebuilt its cache at boot by itself, and Settings shows **Sounds & Haptics** with
     Ringtone → Haptics. A pattern tap does not buzz and makes no new IOKit lookups in mediaserverd: the
     vibe engine has no haptic output device and gives up silently. Remaining work is the haptic audio
     output: an AudioServerPlugIn (a HAL device with a haptic output stream) that feeds the AW8624 in RTP
     mode through /dev/vib.
   - **Haptics by default (2026-12-20):** iOS vibration works end to end (Settings patterns buzz; see
     docs/HAPTICS-design.md). Defaults now: `mkadt.py --device gauguin` adds /arm-io/vibrator,
     /product/haptics (closed-loop, supports-3rd-party-haptics) and /product/audio; xnu 0121 turns the
     AW8624 driver on when /arm-io/vibrator exists (`sweetvib=0` turns it off, `sweetvib=1` still forces
     it on). Root images: `sweet-root-tweaks.py --keep-virtualaudio`, then install SweetHaptics.driver
     (haptics workflow) into /System/Library/Audio/Plug-Ins/HAL. Image: shim-boot-hap121.img (kernel 0121,
     ADT shim/out/gauguin-hap.adt from mkadt, rtp120's boot-args without sweetvib=1).
     **Confirmed (hap121 boot, 2026-12-20):** no sweetvib boot-arg; the driver came up from the ADT node
     (`/dev/vib`, `/dev/vibpcm`), VirtualAudio built the actuator VAD on SweetHaptics' `Actuator`, and a
     Ringtone → Haptics pattern buzzed (user-tested).
   - **UFS freeze investigation (2026-12-20).** Two saved kernel logs from frozen Wi-Fi boots (wifi117c: 244
     timeouts, vibadt: 380); the good Wi-Fi boots have 0. What the logs show and rule out:
     - The first command to time out is an ordinary READ/WRITE(10) (later also SYNCHRONIZE CACHE); after that
       every command times out, because the driver only clears slot 0 and never resets the host or link.
       No SMMU fault, SError or panic is logged.
     - Timing: in the good boots the modem's EFS sync (rmtfs writes modemst1/2, 5120 sectors = 2.5 MB, to its
       image file on UFS) comes 60-90 s after wland starts; the frozen boots' first timeout is at about the
       same point, and their wland logs stop before any rmtfs write. So a burst of writes at that moment is
       the likely trigger, but the good boots do the same write without trouble.
     - Not the regulators: wland's RPMh votes are the same in good and frozen boots, and none is a UFS rail
       (stock DT: vcc ldoe7, vccq2 ldoa12, PHY ldoa18/ldoa22; wland votes ldoa4/a7/e2/e10/e11). Its cx/mss
       votes are proxy votes at the top level (index 6 of 16, as downstream), never lowered, so not a CX drop.
     - Not memory overlap: UFS DMA (UTRL, UCD, 1 MiB bounce) is in XNU's own RAM at 0x104xxxxxx (high bank);
       rmtfs's hyp_assign covers 0xc9001000 +0x280000 only.
     Next: xnu 0122 logs the host state at the first timeouts (IS, HCS, doorbell, UIC error codes, OCS) and the
     last 16 commands with timings, plus any command slower than 500 ms. A Wi-Fi boot that freezes then says
     whether the link (UIC errors), the host (fatal error bits) or the device (nothing set) stopped.
     **ufs122 boot (2026-12-20, Wi-Fi on, haptics ADT):** `wland auto` started at boot; the modem's EFS sync
     (rmtfs write) happened; 0 UFS timeouts and 0 commands slower than 500 ms in 6+ minutes. No freeze this
     time (it hit about half the Wi-Fi boots before), so nothing caught yet. shim-boot-ufs122.img stays the
     Wi-Fi test image: the next freeze prints its diagnostics in the kernel log.
     **ufs122b boot (2026-12-20): freeze caught.** A few minutes after wland started, a 1-block WRITE(10) never
     completed (OCS still 0xf, doorbell stuck). The commands just before it took 18-42 us, so storage wasn't
     slowing down. Host state at the first timeout: IS 0x4 (UE, UIC error), HCS 0x10f (host still "ready"),
     UECPA 0x80000011 (lane 0 PHY error + PA generic error, which is a line reset), UECDL 0x8000e002
     (TCx replay timer expired, PA_INIT error, PA error indication). From then on no new UIC errors: the
     UniPro link is down and the driver can't bring it back (Linux treats DL PA_INIT as fatal and resets
     the host). SSH stopped working right away (sshd can't page in).
     Likely cause: the UFS PHY's ref_clk is `<&rpmhcc 20>` = RPMH_QLINK_CLK, the RPMh ARC resource
     `qphy.lvl` (Xiaomi gauguin-r-oss: include/dt-bindings/clock/qcom,rpmh.h, drivers/clk/qcom/clk-rpmh.c
     `DEFINE_CLK_RPMH_ARC(lagoon, qlink, qlink_ao, "qphy.lvl", 0x1, 4)`). QLink is also the modem's link to
     its RF chip, so the modem votes that resource too. Nothing on our apps side votes it (ABL's vote
     doesn't stay), so the clock stays on only until RPMh re-aggregates. When the modem drops its own
     vote, the UFS reference clock stops and the link fails. That would explain why it only happens with
     the modem running, after a variable delay.
     Fix to test: xnu 0123 votes `qphy.lvl` = 1 from the apps DRV in gauguin_power_init (`sweetqlink=0`
     skips it) and logs any UIC error when it happens. If freezes stop across several Wi-Fi boots, this
     is the cause. If not, the next step is host/link recovery in sweet_ufs (HCE reset, link startup,
     power mode change).
     **ufs123 boot (2026-12-20, 0123 QLink vote, Wi-Fi on):** wland auto started, the modem's EFS sync
     (rmtfs write) happened, and in 7+ minutes there were 0 UFS timeouts, 0 UIC errors and 0 slow commands.
     One clean boot proves little (ufs122 was clean too). The vote's own log line is printed before USB
     networking is up, so the log helper never receives it, and the phone has no dmesg/sysctl to read the
     message buffer: the vote result isn't confirmed. Next kernel: repeat the vote result in a later
     status line so it can be checked.
     **ufs123b boot (2026-12-20, same image):** clean again: wland auto running, rmtfs write done, 0 UFS
     timeouts, 0 UIC errors, 0 slow commands in 7+ minutes. Tally with Wi-Fi on: before 0123, 4 of 8
     boots froze (3 of the 6 earlier ones, two of them logged as wifi117c and vibadt, plus ufs122b); with
     0123, 0 of 2 so far.
     **ufs124 boot (2026-12-20, 0124: vote result repeated each minute):** `SWEET POWER: qphy.lvl (UFS ref
     clock) boot vote -> 0 (ok)`, so the vote does land. wland auto running, rmtfs write done, 0 UFS
     timeouts, 0 UIC errors, 0 slow commands in 7+ minutes. Tally with Wi-Fi on: before 0123, 4 of 8
     boots froze; with the vote, 0 of 3 (about a 1-in-8 chance at the old rate). Not yet proven. If
     it holds over more boots, make Wi-Fi the default again (drop sweetwifi=0).
   - **Wi-Fi by default again (2026-12-20):** after the UFS ref clock vote (xnu 0123, confirmed by 0124's
     `boot vote -> 0 (ok)` line), the default image is shim-boot-ufs124.img: kernel 0124, ADT
     shim/out/gauguin-hap.adt (haptics), and hap121's boot-args without `sweetwifi=0`, so wland starts at
     boot:
     `debug=0xc serial=3 cpus=8 keepsyms=1 -enable_kprintf_spam -noprogress rd=ufsroot0 unentitled_ios_sim_launch=1 ignition_level=1 wdt_test=no_user_checkin ufsrw=1 rootrw=1 launchd_unsecure_cache=1 wdt=-1 sweetfb_noconsole=1 sweetfb_hz=30 sweetusb=2 sweetkeys=1 sweettouch=1 sweetusbstep=0 sweetcpufreq=1 sweetfast=0xc0 sweetgpu=5 sweetmtl=2`
     (`sweetiolog=mediaserverd` dropped too; it was only for the haptics tracing). The fix rests on 3
     clean Wi-Fi boots, not a long run: the 0122 diagnostics stay in, so a freeze in normal use logs the
     host state and the last 16 commands (with the log helper running). `sweetwifi=0` or
     /var/local/wland.off still turns Wi-Fi off, and `sweetqlink=0` drops the vote for an A/B test.
   - **Sound, step 1 (2026-12-20): amps answer, audio DSP boots.** Hardware (live DT): speaker amp cs35l41@40
     and earpiece amp cs35l41@41 ("RCV") on qupv3_se7_i2c = i2c@984000 (QUP wrapper 1 SE1, gpio27/28 function
     qup11), one reset line gpio47 for both; they are fed from LPASS tertiary MI2S, which the audio DSP owns
     (sound card qcom,kona-asoc-snd "lito-lagoonqrd-snd-card", all ports msm-dai-q6). Xiaomi didn't publish the
     audio techpack; mainline Linux's cs35l41 and qdsp6 (q6afe/q6asm/q6adm) drivers are the reference. ios-flame
     has no audio. The ADSP firmware (adsp.mdt + .bNN) was already in /var/local/fw/modem.
     New tool tools/audio/audiod.c (workflow audio; wland's pmem.c/smem.c from the same ios-flame commit),
     installed as /usr/local/bin/audiod, run by hand over SSH (not started at boot):
     - `audiod gpio`: before, gpio47 was an input pulled down (amps held in reset); SDA/SCL read high.
     - `audiod amp`: GCC wrap1 S1 clock (vote 0x52000 bit 21, RCG 0x22148, CBCR 0x22144), GENI I2C as
       gauguin_haptic.c, gpio47 driven high. Both amps answer: DEVID 0x00035a41, REVID 0xb2, OTPID 1,
       PWR_CTRL1 0 (GLOBAL_EN off, standby). Linux's driver checks DEVID 0x35a40; what the low bit means is
       still open.
     - `audiod adsp`: votes lcx.lvl / lmx.lvl index 5 (corner 384, the DT's vdd_lpi_cx/mx), creates SMP2P out
       item 429 (SMEM host 2, IPCC client 3 signal 2), loads the relocatable image (34 segments, 0x89200000-
       0x8ba00000, 19.1 MB) into pil_adsp_mem 0x88d00000+0x2800000 via PAS 1 (init 0/0, mem setup 0/0,
       auth+reset 0/0) after the AOP load_state message. Ready after 100 ms: slave-kernel = 6 (ready,
       handover); inbound item 443 also has "smp2p" and "sleepstate_see" entries. No faults, wland unaffected.
     Next (step 2): the DSP's GLINK edge and APR (q6core ready, AFE port start on tertiary MI2S RX, an ASM
     playback stream with a shared-memory buffer), then a test tone; amp setup is step 3.
   - **Sound, step 2 so far (2026-12-20): the DSP's audio core is ready, but its sensors PD kills it after
     ~40 s.** audiod now has adsp_link.c (GLINK over SMEM, host 2, items 478-480, IPCC client 3 signal 0) and
     qrtr_adsp.c (QRTR on IPCRTR, pd-mapper from adspr/adspua/adsps.jsn, wland's TFTP server with read-write
     folder /var/local/fw/adsp-rw). `audiod run [SECS]` restarts a crashed DSP (PAS shutdown, AOP
     load_state off/on, SMP2P SSR ack), boots it and serves the link. Results:
     - First boot without QRTR: crashed some minutes later, SMEM item 423 = "err_qdi.c:1045:EF:sensor_process:
       ... dog_virtual_user.c:240:USER-PD DOG detects stalled initialization".
     - Run from SSH, iOS coalesced audiod's 100 ms sleeps to about 1 s each (it gets background QoS), so the
       first restart attempt looked hung. Fixed: user-interactive QoS and clock-based waits. Restart now works.
     - With QRTR: ready 118 ms after release; GLINK version features 0x7; the DSP opens fastrpcglink-apps-dsp,
       LOOPBACK_CTL_LPASS, apr_audio_svc and IPCRTR; QRTR HELLO from node 5; 11 DSP servers (0x301, 0x42
       inst 0x4a, 0x1004, 0x2b inst 0x14, 0xf x3, 0x190, 0x33 x2, 0x18); pd-mapper lookups tms/servreg (3
       domains), avs/audio (1), tms/pdr_enabled and tms/pddump_disabled (0). No TFTP requests.
       APR on apr_audio_svc: AVCS_CMD_ADSP_EVENT_GET_STATE answers **1 (ready)**; AVCS_GET_VERSIONS answers 80
       bytes (audiod's parse of it is wrong: it starts with a build id).
     - 40 s after boot, every time: pd-mapper gets a PD failure report for sensor_process ("USER-PD DOG detects
       stalled initialization") and the DSP goes ERR-FATAL (state 0x107). TFTP is never asked for anything,
       so the sensors PD is waiting on something else, most likely the fastrpc channel: on Android, sscrpcd
       attaches to the sensors PD over fastrpc and serves its file reads (registry and config), and mainline
       phones with sensors on the ADSP run hexagonrpcd for the same reason (from memory, not verified here).
     Both ways forward need DSP DMA to our memory through the apps SMMU (DT: audio ion iommus <&apps_smmu
     0x1001 0x0>, sid mask 0xf; fastrpc has its own context banks): the APR playback buffer, and fastrpc's
     argument buffers. The audio core can be used within the 40 s window meanwhile (audiod run restarts it).
   - **fastrpc server: the DSP stays up (2026-12-20).** audiod now serves the sensors PD like stock sscrpcd
     does, and the DSP ran 300 s with no crash (before: dead at 40 s every time). Pieces:
     - `dsp_smmu.c`: fastrpc addresses are 32 bits (the session's bank number goes in bits 32+), and pmem
       buffers lie above 4 GiB (e.g. 0x105ca8000), so a translation-off bank (wland's WLAN stream) does
       not work. The stock fastrpc streams (compute banks 10-12: SIDs 0x1003, 0x1004, 0x1005, mask 0) get
       SMRs 6-8 -> CB5 with a stage-1 page table (4 KiB granule, T0SZ 32, IOVA 0x80000000 + 64 MiB,
       non-cacheable, faults terminate and are logged). On exit (also SIGINT/TERM/HUP) the S2CRs go to
       fault first, then the buffers are freed (pmem keeps buffers past exit); the next run reuses the
       SMRs and bank. SMMU: sCR0 0x00220406, ID2 0x5111, 71 SMRs, 63 banks.
     - `fastrpc.c` (own code, from the downstream adsprpc layout and Qualcomm's quic/fastrpc IDLs;
       hexagonrpc used as a reference only, GPL-3): invokes on fastrpcglink-apps-dsp, session bank 3;
       INIT_ATTACH to the sensors PD (pd 2), adsp_default_listener open + register, listener init2,
       then next2 carries the DSP's reverse calls: apps_remotectl, apps_std, apps_mem (INIT_MMAP),
       adspmsgd_apps. Files are served from `/var/local/fw/adsp-fs` on the phone (not in git):
       `vendor/etc/sensors/` from `research/vendor/vendor.img` and `persist/sensors/` copied from
       `port/backup/persist.img` (both read with `debugfs -R "rdump ..."`; the images are unchanged),
       plus `sys/devices/soc0/*`, which audiod writes from SMEM item 137 (platform 35 "GAUGUIN",
       soc_id 459, revision 1.0, platform_version 1638400, subtype 0). Writes are allowed only
       under the persist/ copy; `..` is resolved by component and must not leave the root.
     - Sequence seen: hw_platform, sns_reg_config, the six soc0 files, the registry dir (119 files),
       the 41 config JSONs; it then rewrites registry entries through `registry/../temp.json` + rename.
       Without the soc0 files and config it failed 5 s in: "SNS_REG_INIT ... sns_registry_sensor.c:94".
     - Run (audiod-run6): ready 116 ms, attach -> 0, 1507 reverse calls, 0 SMMU faults, 0 missing
       files, audio core ready, DSP alive at 300 s. Fixed on the way: after `audiod stop` the state
       reads 0x10e (ready stays set next to stop-ack), which `run` took for a running DSP.
     - Not done: when audiod exits the DSP keeps running but its fastrpc streams fault and the sensors
       PD has no listener; audiod has to become a daemon before the DSP is left running. The root PD
       listener (AUDIOD_ROOTPD=1) is untested.
   - **Speaker port and stream code: the DSP plays a tone into the speaker port (2026-12-20).** `q6.c` now holds APR (moved out
     of audiod.c) plus the AFE/ADM/ASM path, after Xiaomi's own gauguin-r-oss audio-kernel
     (MiCode/vendor_qcom_opensource_audio-kernel 91b2cd73): the speaker is **TERT_TDM_RX_0** (port 0x9020,
     group 0x9120; not MI2S: vendor `mixer_paths_lagoonqrd.xml` and `audio_platform_info_intcodec.xml`),
     8 slots x 32 bits, channels in slots 0/1, bit clock = rate x 256 (TER TDM IBIT 0x204), then a COPP
     (ADM open v5, default topology), ASM session 1 (shared memory through the audio ion stream 0x1001,
     now a fourth SID on CB5; address msw = 1), 16-bit stereo 48 kHz writes. `AUDIOD_TONE=SECS audiod run`
     plays 1 kHz at -20 dBFS; amps and TDM pins are not touched, so nothing leaves the SoC.
     - Findings: AVS 2.9.0.0 (`AVCS_CMD_GET_FWK_VERSION`): core 3 v5, AFE 4 v9, ASM 7 v2, ADM 8 v4, ...
       The core answers; AFE and ASM take the packets (GLINK releases them) but never reply. They live in
       the DSP's **audio PD**, which the apps side creates: adsprpc `INIT_CREATE_STATIC "audiopd"` (handle 1,
       method 8, pd 1) as `audioadsprpcd` does; audiod now does this and serves its files. It reads
       `adsp_avs_config.acdb` (vendor `etc/acdbdata`), loads `fluence_voiceplus`/`mmecns` from the `dsp`
       partition (`port/backup/dsp.img`, read with debugfs; files on the phone only under
       `/var/local/fw/adsp-fs/vendor/{dsp/adsp,etc/acdbdata,lib/rfsa/adsp}`), maps 4 buffers through apps_mem,
       and the core state goes 1 -> 5 within ~6 s. The AFE still does not answer in 40 s.
     - **Remote heap (2026-12-20): given, not the cause.** As adsprpc does at the create: 3 MiB (quic/fastrpc
       memlen) below 4 GiB (adsp_mem alloc-ranges), hyp-assigned HLOS -> VMIDs 0x16, 0x25 RWX (MP 0xc/0x16,
       wland's rmtfs layout), passed as the create's page. pm_alloc memory is above 4 GiB (XNU runs in the
       high bank), so it is fixed low RAM **0xcc000000 +3 MiB** (free gap between rmtfs 0xc9001000 +0x280000
       and the GPU's 0xd0000000), zeroed through pmem's device mapping. Given back to HLOS after the DSP
       stops; `/var/local/audiod-rheap` records "the DSP's, this boot" so a crashed run does not assign it
       again (rmtfs saw repeated assigns hang). Run 14: assign 0, PD created with 3145728 bytes, given back
       0 at exit; the PD no longer asks for apps_mem pages, but the AFE is still silent for 40 s.
       `AUDIOD_NOHEAP=1` skips it.
     - **Servreg (run 15):** audiod registers as a listener with the DSP's servreg notifier (QRTR 0x42
       instance 74, `REGISTER_LISTENER` 0x20, acks `STATE_UPDATED` 0x22 with 0x23) for root_pd, sensor_pd
       and audio_pd: all three answer **UP** (0x1fffffff), audio_pd even before our create. Not the cause.
     - **The cause: our APR header (run 16, 2026-12-20).** `hdr_field` was 0x150 = message type 1
       (`APR_MSG_TYPE_CMD_RSP`): every packet was a *response*. Commands are type 2 (`SEQ_CMD`): 0x250
       (apr.h `APR_HDR_FIELD(APR_MSG_TYPE_SEQ_CMD, 5 words, 0)`). The core answered the "responses" anyway;
       AFE and ASM dropped them. Fixed, the AFE answers at once and the whole path works: TER TDM IBIT
       clock, group config/lane mask/enable, port config/slot mapping/start, ADM open (default topology,
       COPP 0), ASM map/open/route/media format/run, then 502 buffers of 20 ms in 10.02 s (50/s real time),
       **0 underflows, 0 write errors**, clean teardown, DSP stop, heap back to HLOS. **Step 2 done**: the
       DSP plays a 1 kHz tone into TERT_TDM_RX_0. Nothing left the SoC: amps untouched, TDM pins not muxed.
       (The heap and the servreg listener stay: stock does both; the heap was not what was missing.)
   - **Sound, step 3 (2026-12-20): the speaker plays a tone.** `AUDIOD_TONE=SECS
     AUDIOD_SPK=DB audiod run` (tools/audio/cs35l41.c + hooks in q6.c, called in ASoC's order around the AFE
     port). The amps are **CS35L41LV** (DEVID 0x35a41, which Xiaomi's driver accepts; REVID B2, OTPID 1).
     Reference: Xiaomi's own cs35l41 driver in their audio-kernel (MiCode/vendor_qcom_opensource_audio-kernel
     91b2cd73 `asoc/codecs/cs35l41`; the audio techpack *is* published there). Sequence: fresh reset on
     gpio47, OTP_BOOT_DONE, IRQ mask, B2 errata, OTP trims (otp_map_1 from word 4 for the LV part), DSP1 CCM
     off, the DT's boost (1 uH, 15 uF, 4 A: K1/K2 0x24, slope 0x75, IPK 0x40), temp-warn 3, SDOUT hi-Z 1,
     BST_VCTRL2 5; ASP TDM DSP-A slave (kona.c TDM build), 32-bit slots, 16-bit words, 48 kHz, PLL from the
     12.288 MHz SCLK (refclk 0x33); ASPRX1 in slot 1 (`cirrus,right-channel-amp`; vendor mixer
     `ASPRX1 Slot Position` 1), `PCM Source` = ASP (DAC_PCM1_SRC 0x08: no Cirrus protection firmware), analog
     gain 0 (stock 16), digital volume capped at -10 dB. On: ASPRX1 enable, class H, AMP_EN, pup patch,
     GLOBAL_EN; IRQ1_STATUS1 error bits (short, overtemp/warn, boost) polled every 100 ms stop the tone; off:
     GLOBAL_EN 0, PDN_DONE, pdn patch. Pins (DT tert_tdm_pinctl): gpio72 SCLK / gpio74 WS / gpio73 DOUT
     mi2s_2 = func 1, gpio60 DIN func 3, 8 mA; afterwards pulled-down GPIO inputs and the amps back in reset.
     Stock runs this port at 96 kHz S24_LE (mixer defaults); 48 kHz 16-bit here.
     - Run 17: -20 dBFS tone, -40 dB, gain 0, 5 s: amp set up with 0 I2C errors (VOL 0xb600 = -40 dB), on
       with no error bits, 253 buffers in 5.0 s, 0 underflows, off with PDN_DONE, pins and reset restored.
       Not heard (-60 dB below full scale at the lowest gain).
     - **Run 18: heard.** Same tone at -30 dB digital volume, gain 0, 8 s: 401 buffers in 8.0 s, 0 underflows,
       no amp error bits, clean power-down. **Step 3 done: gauguin plays sound through its speaker under iOS**
       (1 kHz from the audio DSP over TERT TDM into the CS35L41LV). Still without speaker protection: keep
       the -10 dB digital cap and gain 0 until a limiter exists.
     - Next (step 4): a "Speaker" output device in the SweetHaptics HAL plug-in feeding the ASM stream, and
       audiod as a daemon (DSP, PDs and stream kept up) instead of a one-shot run.
   - **Sound, step 4 design (2026-12-20, not started in code).** From SweetHaptics.c and HAPTICS-design.md:
     - Plug-in: replace the `Speaker (silent)` device (UID `SweetHaptics_Silent`, frames discarded) with a
       real one. UID **`Speaker`**: VirtualAudio's DeviceFactory picks the device class by physical UID
       ("Speaker" is in its list), so it should build the default/speaker VADs on it, as `Actuator` did for
       haptics. Stereo Float32, 48 kHz; WriteMix converts to S16 (speaker = right channel, or mono mix) and
       hands it on without blocking (drop on overrun, count drops).
     - Transport plug-in -> audiod: mediaserverd's sandbox allowed `/dev/vib`; a unix socket or FIFO under
       /var may be denied. Try a socket first and log the open result via `/dev/vib`; fallback is a small
       kernel ring node (like `/dev/vibpcm`) that audiod reads.
     - audiod daemon mode (`audiod serve`): boot the DSP and PDs once, keep the ASM stream and AFE port up
       while samples arrive, fill the DMA buffers from the ring (silence on underrun), amp on at first
       samples and off (plus port stop, pins to sleep) after ~2 s idle; keep the -10 dB / gain 0 cap;
       stop the DSP on exit. Started by hand over SSH first; a launchd plist only with the user's OK.
     - Test: a ringtone preview in Settings, then the volume buttons.
   - **Sound, step 4 progress (2026-12-20).** Code in place, plug-in **not installed yet** (user: not yet).
     - `audiod serve` (tools/audio/audiod.c): DSP and PDs as `run`, until SIGTERM (then the DSP stops and the
       heap goes back). FIFO `/var/tmp/sweetaudio.pcm` (0666), stereo S16 48 kHz, mixed to mono; read only
       while the ring holds < 100 ms, so a blocking writer is paced by the DSP. A session (`q6_play`, the
       tone code with a sample source) runs while samples come, ends after 2 s without any.
     - Test serve1: `cat beeps.raw > /var/tmp/sweetaudio.pcm` (3 x 0.5 s 660 Hz, -20 dBFS, at -30 dB):
       session started on arrival, 144000 frames played in real time, 0 underflows, amp off on idle. Not
       listened to (user had headphones on).
     - SweetHaptics (built, commit 926ce34): device 4 is now UID/name `Speaker`; WriteMix -> S16 -> FIFO,
       non-blocking PIPE_BUF writes, F_SETNOSIGPIPE, all-zero cycles skipped, open errors logged via
       `/dev/vib`. To install: keep the current bundle as `/var/local/SweetHaptics.driver.v6`, copy the new
       one to `/System/Library/Audio/Plug-Ins/HAL/`, restart mediaserverd, start `audiod serve`, then a
       ringtone preview. Open: whether VirtualAudio adopts a `Speaker` UID device without more properties
       (data sources, volume), and whether mediaserverd's sandbox lets the plug-in open the FIFO.
   - **Sound, step 4: plug-in installed, iOS does not route to it yet (2026-12-20).** Installed with the user's OK
     (original bundle `/var/local/SweetHaptics.driver.v6`, first Speaker build `.v7`). mediaserverd is fine
     and haptics still work. VirtualAudio adopts the device as `Device_Speaker_Aspen` (ports `pspk`, `pspr`
     telemetry, `pstp` tap), and MediaExperience lists "New port: Speaker (kpsp)", but a ringtone preview
     still plays to `vdef` on **`pnul` (Null_Device)**: no StartIO on the Speaker, nothing reaches audiod.
     Findings (unified log; `OSLOGDUMP_FLAGS=0x3 oslogdump -l SECS` adds info/debug messages):
     - VirtualAudio admits only some devices (Actuator, Null) until "SerializationContext is ready.
       Allowing all devices"; the default route (`rplc`) is built before that, so on pnul. The Speaker
       arrives ~100 ms later. Publishing it 10 s later (plug-in `spkdelay`, default 10) changes nothing.
     - On the Speaker's port update the RoutingManager tries "to find a valid replacement route", finds
       none (no "Found a valid replacement route"), and keeps pap -> pnul ("Redundant concrete route(s)").
       So the routing database for category csav has no route the Speaker port satisfies, or rejects it.
     - UID `Codec` (spkuid=Codec) is rejected: "The HAL returned input stream size of 0" (needs inputs).
     - Routing classes in use: `RoutingSettings_N71`, `RoutingHandler_Playback_GenericConfig1`.
   - **Sound, step 4: iOS routes to the speaker (2026-12-21).** Cause found with VirtualAudio's own traces:
     integer 6 for `traceroutingmanager`, `traceportmanager`, `traceroutinghandler` in
     `/var/mobile/Library/Preferences/com.apple.coreaudio.plist` (mediaserverd runs as mobile; kill cfprefsd
     after writing the file, restart mediaserverd). This was set for two restarts only and then the original
     prefs were put back (backup `/var/local/com.apple.coreaudio.plist.orig`). Don't add `traceroutingutilities`:
     with it VirtualAudio stalls in start-up while dumping the route lists ("PlugIn is not initialized yet").
     The trace: the concrete route `pap -> pspk` builds, but each default route also needs routes for 9
     alternate VADs, and the **mandatory Hawking VAD (`vhaw`, "Hey Siri" mic)** has only `[ phki / pap ]`
     next to the speaker ("Connection [ phki / pap ] is required ... source is connected: 0"). Recursion
     fails, so VirtualAudio falls back to pnul, where a null input (`pnli`) is allowed.
     Fix (commits 1632a6e, 3438d01): the plug-in publishes a third device, UID `Hawking` (DeviceFactory ->
     `Device_Hawking_Aspen`, port `phki` "Hawking Input"), one mono input reading silence; `hawking=0` in
     `sweethaptics.conf` leaves it out. Result: "Route change reason: rnwd", vdef = `pap -> pspk` (Speaker),
     vhaw on Hawking, vzzz still on Actuator. Other DeviceFactory UIDs: Codec, Baseband Voice, USB Audio
     Output, USB IDAM, Voice, Reference, Speaker, AppleSongbirdDSP, PuffinInput/Output, Actuator, AOP Audio-1,
     DigitalMic/Mic/Digital Mic, Hawking, Halogen.
   - **Sound, step 4: heard (2026-12-21).** The user heard a ringtone preview (Settings -> Sounds) through
     the speaker, iOS -> SweetHaptics Speaker -> FIFO -> `audiod serve` -> DSP -> CS35L41: "very quietly" at
     -30 dB; still too quiet at -20 dB (session: 286720 frames in, 0 dropped). The user picked **-5 dB**,
     now the cap and serve's default (commit 34bde39; SPK_MAX_DB was -10). No speaker protection yet, so
     long loud playback is at the user's risk. Notes:
     - `audiod serve` is started by hand after each boot:
       `nohup /usr/local/bin/audiod serve > /var/local/audiod-serve.log 2>&1 < /dev/null &` (pid in
       `/var/local/audiod.pid`). A launchd job needs the user's OK.
     - Restarting it right after a stop can fail ("adsp: no ready in 30 s", DSP state 0): wait about a
       minute between stop and start, or retry.
     - The phone's toybox grep has no `\|`: use `grep -e A -e B`.
     - Previous binary `/var/local/audiod.prev`.
   - **Sound at boot (2026-12-21, user's OK):** launchd job `org.sweet.audiod` runs `/bin/sh
     /usr/local/bin/audiod-boot.sh` (tools/audio/audiod-boot.sh) as root, added to
     /System/Library/xpc/launchd.plist with tools/launchd-add-audiod.py (original kept on the phone as
     launchd.plist.pre-audiod; launchd.plist.pre-wland is the one before Wi-Fi). The script waits 30 s
     (keeps the DSP's SMMU setup clear of wland's), keeps the last boot's log as audiod-serve.log.prev,
     runs `audiod serve` and retries once if it exits within 2 minutes. Off: `touch /var/local/audiod.off`.
     Undo: copy launchd.plist.pre-audiod back over launchd.plist. Tested with a reboot (ufs124 boot,
     2026-12-21): launchd ran it, "try 1", -5 dB, DSP ready, "serve: ready", about a minute after boot.
   - **Saved before the user formatted userdata (2026-12-21).** userdata holds the iOS root, so the
     install must be redone. Local copies (gitignored) in `research/phone-save-2026-12-21/` (SHA256SUMS):
     `var-local.tar` (all of /var/local except wlan.conf: firmware copies, sensors registry the DSP wrote,
     SweetHaptics.driver.v1-v7, logs, sweethaptics.conf, coreaudio prefs backup, MobileGestalt backups),
     `system-ours.tar` (/usr/local, the patched launchd.plist and its .pre-audiod/.pre-wland, the installed
     SweetHaptics.driver), `prefs.tar` (MobileGestalt cache, com.apple.coreaudio.plist). After the
     reinstall: put back /var/local, /usr/local and the plug-in, then rebuild launchd.plist from the new
     install's own copy with launchd-add-wland.py and launchd-add-audiod.py (not the saved one, if the
     install changed). The Wi-Fi network has to be entered again.
     - One DSP restart (run 12, right after the previous run's exit stop) never reached ready in 30 s
       (state 0); the next run booted it normally. Intermittent.
     - **Phone reset**: after a run that left the DSP up with the audio PD (no listener, streams faulting),
       the phone reset by itself ~6 min later (console ends mid-command, no panic). audiod now stops the
       DSP at exit (stream teardown, DSP stop, then streams fault); `AUDIOD_KEEP=1` keeps it running.
