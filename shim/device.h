#pragma once
/*
 * Per-device constants for the boot shim. Pick one with -DDEVICE_<NAME>
 * (build.sh: DEVICE=sweet|gauguin, default sweet). All values come from the
 * device's live FDT (/sys/firmware/fdt).
 */

#if defined(DEVICE_GAUGUIN)
/* Xiaomi Mi 10T Lite (gauguin), SM7225 "lagoon". Panel: xiaomi 42 02 0b, DSC video mode. */
#define DEVICE_NAME		"gauguin"
#define FB_BASE			0xa0000000UL	/* reserved-memory cont_splash_region, +0x2300000 */
#define FB_W			1080
#define FB_H			2400
#define UFS_BASE		0x01d84000UL	/* ufshc@1d84000 */
#define GICD_BASE		0x17a00000UL
#define GICR_BASE		0x17a60000UL
#define GICR_SIZE		0x100000UL
#define PSHOLD			0x0c264000UL	/* restart@c264000 */
#define IMEM_RESTART_REASON	0x146aa65cUL	/* qcom,msm-imem@146aa000 restart_reason@65c */
/* RAM bank XNU runs in (mkadt.py --highmem): plain DRAM, no carve-outs */
#define LOG_RAM_LO		0x100000000UL
#define LOG_RAM_HI		0x200000000UL

#elif defined(DEVICE_SWEET) || !defined(DEVICE_NAME)
/* Redmi Note 10 Pro (sweet), SM7150. */
#define DEVICE_SWEET		1
#define DEVICE_NAME		"sweet"
#define FB_BASE			0x9c000000UL	/* reserved-memory cont_splash_region */
#define FB_W			1080
#define FB_H			2400
#define UFS_BASE		0x01d84000UL	/* ufshc@1d84000 */
#define GICD_BASE		0x17a00000UL
#define GICR_BASE		0x17a60000UL
#define GICR_SIZE		0x100000UL
#define PSHOLD			0x0c264000UL
#define IMEM_RESTART_REASON	0x146aa65cUL	/* qcom,msm-imem restart_reason@65c */
#define LOG_RAM_LO		0x100000000UL	/* mkadt.py --highmem bank */
#define LOG_RAM_HI		0x1fe000000UL	/* 0x1_00000000 + 0xfcc00000, 32MB-aligned down */

#else
#error "unknown DEVICE"
#endif

#define FB_PHYS			FB_BASE
#define FB_STRIDE		(FB_W * 4)	/* a8r8g8b8, matches mainline simplefb */
