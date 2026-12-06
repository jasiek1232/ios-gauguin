/*
 * PROBE=usb (gauguin): read-only look at the USB state ABL leaves after
 * `fastboot boot`, one line per access so a hang shows where it stopped.
 * GCC offsets from Linux gcc-sm6350.c; DWC3 at 0x0a600000, QSCRATCH at
 * 0x0a6f8800 (dwc-usb3-msm wrapper). Nothing is written.
 */
#include <stdint.h>
#include "console.h"
#include "usbprobe.h"

#define GCC	0x00100000UL
#define DWC3	0x0a600000UL
#define QS	0x0a6f8800UL
#define OFF	(1U << 31)

static inline uint32_t rd(uintptr_t a)
{
	uint32_t v = *(volatile uint32_t *)a;
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

#define G(label, off)	(v = rd(GCC + (off)), con_hex2(label, "off=", (off), "val=", v), v)
#define D(label, off)	do { con_hex2(label, "off=", (off), 0, 0); con_hex2(label, "val=", rd(DWC3 + (off)), 0, 0); } while (0)

/*
 * apps_smmu (qcom,qsmmu-v500, SMMUv2) at 0x15000000: the USB stream is
 * SID 0x540 (DT iommus = <&apps_smmu 0x540 0>, qcom,skip-init: Linux keeps
 * what ABL set up). Find its SMR/S2CR and context bank and walk the page
 * table for ABL's event buffer and for a high PA. Read-only.
 */
#define SMMU	0x15000000UL
#define USB_SID	0x540

static uint64_t rd64(uintptr_t a)
{
	return rd(a) | ((uint64_t)rd(a + 4) << 32);
}

/* AArch64 LPAE walk, 4 KiB granule, from TTBR with the given T0SZ. */
static void smmu_walk(const char *label, uint64_t ttbr, uint32_t t0sz, uint64_t iova)
{
	uint32_t ias = 64 - t0sz;
	int level = ias > 39 ? 0 : ias > 30 ? 1 : 2;
	uint64_t table = ttbr & 0x0000fffffffff000ULL;
	con_hex2(label, "iova_hi=", (uint32_t)(iova >> 32), "iova=", (uint32_t)iova);
	for (; level <= 3; level++) {
		uint32_t shift = 39 - 9 * level;
		uint64_t idx = (iova >> shift) & 0x1ff;
		uint64_t d = rd64((uintptr_t)(table + idx * 8));
		con_hex2("  lvl", "n=", level, "lo=", (uint32_t)d);
		con_hex2("  lvl", "hi=", (uint32_t)(d >> 32), 0, 0);
		if (!(d & 1)) {
			con_str("  walk", "INVALID (fault)");
			return;
		}
		if (level == 3 || !(d & 2)) {
			uint64_t pa = (d & 0x0000fffffffff000ULL & ~((1ULL << shift) - 1)) | (iova & ((1ULL << shift) - 1));
			con_hex2("  -> pa", "hi=", (uint32_t)(pa >> 32), "lo=", (uint32_t)pa);
			return;
		}
		table = d & 0x0000fffffffff000ULL;
	}
}

static void smmu_probe(void)
{
	uint32_t idr0 = rd(SMMU + 0x20), idr1 = rd(SMMU + 0x24);
	con_hex2("SMMU", "cr0=", rd(SMMU + 0x0), "idr0=", idr0);
	con_hex2("SMMU", "idr1=", idr1, "idr2=", rd(SMMU + 0x28));
	uint32_t nsmr = idr0 & 0xff;
	uint32_t pgsz = (idr1 & (1U << 31)) ? 0x10000 : 0x1000;
	uint32_t numpage = 1U << (((idr1 >> 28) & 7) + 1);
	uint32_t ncb = idr1 & 0xff;
	int found = 0;
	for (uint32_t n = 0; n < nsmr && n < 256; n++) {
		uint32_t smr = rd(SMMU + 0x800 + 4 * n);
		uint32_t id = smr & 0x7fff, mask = (smr >> 16) & 0x7fff;
		if (!(smr & (1U << 31)) || ((id ^ USB_SID) & ~mask & 0x7fff))
			continue;
		found = 1;
		uint32_t s2cr = rd(SMMU + 0xc00 + 4 * n);
		con_hex2(" smr", "n=", n, "smr=", smr);
		con_hex2(" s2cr", "val=", s2cr, "type=", (s2cr >> 16) & 3);
		if (((s2cr >> 16) & 3) != 0)
			continue;
		uint32_t cb = s2cr & 0xff;
		if (cb >= ncb)
			continue;
		uintptr_t gr1 = SMMU + pgsz;
		uintptr_t cbb = SMMU + (uintptr_t)(numpage + cb) * pgsz;
		con_hex2(" cb", "idx=", cb, "cbar=", rd(gr1 + 4 * cb));
		con_hex2(" cb", "cba2r=", rd(gr1 + 0x800 + 4 * cb), "sctlr=", rd(cbb + 0x0));
		uint32_t tcr = rd(cbb + 0x30);
		uint64_t ttbr = rd64(cbb + 0x20);
		con_hex2(" cb", "tcr=", tcr, "tcr2=", rd(cbb + 0x10));
		con_hex2(" ttbr0", "hi=", (uint32_t)(ttbr >> 32), "lo=", (uint32_t)ttbr);
		con_hex2(" cb", "fsr=", rd(cbb + 0x58), "far=", rd(cbb + 0x60));
		if (!(rd(cbb) & 1))
			continue;	/* MMU off in this bank: no walk */
		uint32_t evlo = rd(DWC3 + 0xc400), evhi = rd(DWC3 + 0xc404);
		smmu_walk(" abl evt", ttbr, tcr & 0x3f, ((uint64_t)evhi << 32) | evlo);
		smmu_walk(" high pa", ttbr, tcr & 0x3f, 0x1046c4000ULL);
	}
	if (!found)
		con_str("SMMU", "no SMR matches SID 0x540");
}

void probe_usb(void)
{
	uint32_t v;
	uint32_t gdsc = G(" gdsc", 0x1a004);
	uint32_t master = G(" master", 0x1a00c);
	G(" sleep", 0x1a014);
	G(" utmi", 0x1a018);
	uint32_t noc = G(" cfgnoc", 0x1101c);
	G(" aggre", 0x3e010);
	G(" phyaux", 0x1a050);
	G(" comaux", 0x1a054);
	G(" pipe", 0x1a058);
	G(" clkref", 0x8c010);
	G(" bcr", 0x1a000);
	G(" qusbbcr", 0x1d000);
	/* GDSC: bit 31 PWR_ON. Branches: bit 31 CLK_OFF. */
	int ok = (gdsc & OFF) && !(master & OFF) && !(noc & OFF);
	con_str("USB", ok ? "gdsc+master+cfgnoc on: reading DWC3" : "power/clock off: DWC3 NOT read");
	if (!ok)
		return;
	D(" snpsid", 0xc120);
	D(" gctl", 0xc110);
	D(" gsts", 0xc118);
	D(" usb2cfg", 0xc200);
	D(" dcfg", 0xc700);
	D(" dctl", 0xc704);
	D(" dsts", 0xc70c);
	D(" evtadr", 0xc400);
	D(" evtsiz", 0xc408);
	con_str("USB", "reading QSCRATCH");
	con_hex2(" qs", "hs=", rd(QS + 0x10), "ss=", rd(QS + 0x30));
	con_hex2(" qs", "gen=", rd(QS + 0x08), 0, 0);
	smmu_probe();
	con_str("USB", "probe done");
}
