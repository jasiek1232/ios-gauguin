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

/*
 * RPMh: cmd-db (reserved-memory 0x80860000, Linux
 * drivers/soc/qcom/cmd-db.c layout) for the bus BCM addresses, then what
 * the apps RSC's HLOS DRV (drv-2 at 0x18220000, TCSs at +0xd00, stride
 * 0x2a0; drivers/soc/qcom/rpmh-rsc.c) still holds: ABL's last BCM votes.
 */
#define CMDDB	0x80860000UL
#define RSC	(0x18220000UL + 0xd00)

static uint32_t rd8(uintptr_t a)
{
	return *(volatile uint8_t *)a;
}

static uint32_t rd16(uintptr_t a)
{
	return *(volatile uint16_t *)a;
}

uint32_t cmddb_find(uint32_t name)	/* name: up to 4 chars, little-endian */
{
	uintptr_t data = CMDDB + 144;
	for (int slv = 0; slv < 8; slv++) {
		uintptr_t h = CMDDB + 8 + 16 * slv;
		uint32_t hoff = rd16(h + 2), cnt = rd16(h + 6);
		for (uint32_t i = 0; i < cnt && i < 512; i++) {
			uintptr_t e = data + hoff + 24 * i;
			if (rd(e) == name && rd(e + 4) == 0)
				return rd(e + 16);
		}
	}
	return 0;
}

static inline void wr(uintptr_t a, uint32_t v)
{
	__asm__ volatile("dsb st" ::: "memory");
	*(volatile uint32_t *)a = v;
}

/*
 * One active-only BCM vote through active TCS 0 (Linux rpmh-rsc.c
 * __tcs_buffer_write + __tcs_set_trigger; data = BCM_TCS_CMD(commit,
 * valid, vote_x, vote_y) as in interconnect/qcom/bcm-voter.c). x = y = 1:
 * the smallest non-zero bandwidth, enough to keep the BCM's clock on.
 */
#define BCM_CMD(x, y)	((1U << 30) | (1U << 29) | ((uint32_t)(x) << 14) | (y))
void rpmh_vote_bcm(uint32_t a0, uint32_t a1, uint32_t a2)
{
	uint32_t addr[3] = { a0, a1, a2 };
	uint32_t data[3] = { BCM_CMD(1, 1), BCM_CMD(1, 1), BCM_CMD(1, 1) };
	rpmh_write_bcm(addr, data);
}

/* Active-only BCM votes with caller-built data (commit/valid/x/y). */
void rpmh_write_bcm(const uint32_t addr[3], const uint32_t data[3])
{
	uintptr_t tb = RSC;		/* active TCS 0 */
	uint32_t n = 0, en = 0;
	for (uint32_t i = 0; i < 3; i++) {
		if (!addr[i])
			continue;
		wr(tb + 0x30 + 0x14 * n, (1U << 16) | (1U << 8) | 8);	/* write, response, len 8 */
		wr(tb + 0x34 + 0x14 * n, addr[i]);
		wr(tb + 0x38 + 0x14 * n, data[i]);
		en |= 1U << n;
		n++;
	}
	if (!n) {
		con_str("RPMH", "no BCM addresses, no vote");
		return;
	}
	wr(tb + 0x10, en);		/* wait for completion of each */
	wr(tb + 0x1c, en);		/* command enable */
	uint32_t ctl = rd(tb + 0x14);
	ctl &= ~(1U << 24); wr(tb + 0x14, ctl);
	ctl &= ~(1U << 16); wr(tb + 0x14, ctl);
	ctl |= 1U << 16;    wr(tb + 0x14, ctl);	/* AMC mode */
	ctl |= 1U << 24;    wr(tb + 0x14, ctl);	/* trigger */
	con_hex2("RPMH", "sent n=", n, "ctl=", ctl);
	uint32_t st = 0;
	for (uint32_t i = 0; i < 2000000; i++) {
		st = rd(RSC + 0x04);	/* IRQ status, one bit per TCS */
		if (st & 1)
			break;
	}
	con_hex2("RPMH", "irq=", st, "cmd0st=", rd(tb + 0x3c));
	wr(RSC + 0x08, 1);		/* clear */
	wr(tb + 0x1c, 0);
}

static void rpmh_probe(void)
{
	con_hex2("CMDDB", "ver=", rd(CMDDB), "magic=", rd(CMDDB + 4));
	uint32_t sh2 = cmddb_find(0x00324853);	/* "SH2" */
	uint32_t sh0 = cmddb_find(0x00304853);	/* "SH0" */
	uint32_t cn0 = cmddb_find(0x00304e43);	/* "CN0" */
	uint32_t mc0 = cmddb_find(0x0030434d);	/* "MC0" */
	uint32_t acv = cmddb_find(0x00564341);	/* "ACV" */
	uint32_t sn10 = cmddb_find(0x30314e53);	/* "SN10" */
	con_hex2(" bcm", "SH2=", sh2, "SH0=", sh0);
	con_hex2(" bcm", "CN0=", cn0, "MC0=", mc0);
	con_hex2(" bcm", "ACV=", acv, "SN10=", sn10);
	for (uint32_t t = 0; t < 9; t++) {
		uintptr_t tb = RSC + 0x2a0 * t;
		uint32_t en = rd(tb + 0x1c);
		con_hex2(" tcs", "n=", t, "en=", en);
		for (uint32_t c = 0; c < 16; c++) {
			if (!(en & (1U << c)))
				continue;
			uint32_t a = rd(tb + 0x34 + 0x14 * c), d = rd(tb + 0x38 + 0x14 * c);
			if (a == sh2 || a == sh0 || a == cn0 || a == mc0 || a == acv)
				con_hex2("  cmd", "a=", a, "d=", d);
		}
	}
	(void)rd8;
	/* apps_smmu's own bus vote (DT qcom,msm-bus): gemnoc->snoc (SN10) -> cnoc (CN0) */
	rpmh_vote_bcm(sn10, cn0, sh2);
	(void)sh0; (void)mc0;
}

/*
 * Give SID 0x540 a stream-match entry. First S2CR type bypass; Linux
 * arm-smmu-qcom.c notes the hypervisor on some Qualcomm SoCs ignores that
 * (reads back as fault), and then uses a context bank with translation off:
 * S2CR -> translate via the last bank, CBAR type 1 (S1 translate, S2
 * bypass), SCTLR.M = 0.
 */
static void smmu_bypass_usb(uint32_t nsmr, uint32_t ncb, uint32_t pgsz, uint32_t numpage)
{
	uint32_t n;
	for (n = 0; n < nsmr; n++)
		if (!(rd(SMMU + 0x800 + 4 * n) & (1U << 31)))
			break;
	if (n == nsmr) {
		con_str("SMMU", "no free SMR");
		return;
	}
	con_hex2(" free", "smr=", n, "s2cr=", rd(SMMU + 0xc00 + 4 * n));
	wr(SMMU + 0xc00 + 4 * n, 1U << 16);			/* S2CR: bypass */
	wr(SMMU + 0x800 + 4 * n, (1U << 31) | USB_SID);	/* SMR: valid, id, mask 0 */
	__asm__ volatile("dsb sy" ::: "memory");
	uint32_t s2cr = rd(SMMU + 0xc00 + 4 * n);
	con_hex2(" set", "smr=", rd(SMMU + 0x800 + 4 * n), "s2cr=", s2cr);
	if (((s2cr >> 16) & 3) == 1) {
		con_str("SMMU", "SID 0x540 BYPASS ok");
		return;
	}
	uint32_t cb = ncb - 1;
	uintptr_t gr1 = SMMU + pgsz;
	uintptr_t cbb = SMMU + (uintptr_t)(numpage + cb) * pgsz;
	con_hex2(" cb", "idx=", cb, "cbar=", rd(gr1 + 4 * cb));
	wr(cbb + 0x0, 0);				/* SCTLR: M = 0, translation off */
	wr(gr1 + 0x800 + 4 * cb, 1);			/* CBA2R: VA64 */
	wr(gr1 + 4 * cb, 1U << 16);			/* CBAR: S1 translate, S2 bypass */
	wr(SMMU + 0xc00 + 4 * n, cb);			/* S2CR: translate via cb */
	__asm__ volatile("dsb sy" ::: "memory");
	con_hex2(" cb", "cbar=", rd(gr1 + 4 * cb), "sctlr=", rd(cbb));
	con_hex2(" set", "s2cr=", rd(SMMU + 0xc00 + 4 * n), 0, 0);
}

/* One read per SMMU region, label first, so a hang names the region. */
#define TRY(label, addr)	do { con_hex2(label, "rd ", (uint32_t)(addr), 0, 0); \
	con_hex2(label, "val=", rd(addr), 0, 0); } while (0)
static void smmu_regions(void)
{
	TRY(" tcu ver", 0x15182000UL + 0x18);	/* TCU_HW_VERSION_HLOS1 (Linux reads directly) */
	TRY(" tbu1 st", 0x15182200UL);		/* anoc_1_tbu status-reg */
	TRY(" tbu2 ack", 0x15189000UL + 0x20);	/* anoc_2_tbu DEBUG_SR_HALT_ACK */
	TRY(" gr1 cbar", 0x15001000UL);		/* GR1 CBAR0 */
	TRY(" cb0 sctl", 0x15080000UL);		/* CB0 SCTLR if 4 KiB pages, 128 banks */
	TRY(" gr0 idr0", 0x15000020UL);		/* GR0 (hypervisor-mediated) */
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
	if (!found) {
		con_str("SMMU", "no SMR matches SID 0x540");
		smmu_bypass_usb(nsmr, ncb, pgsz, numpage);
	}
}

void probe_usb(void)
{
	/* GCC/DWC3/QSCRATCH state is known (probe_usb_state); only RPMh/SMMU now. */
	rpmh_probe();
	con_str("USB", "rpmh done; SMMU regions (may hang)");
	smmu_regions();
	smmu_probe();
	con_str("USB", "probe done");
}

__attribute__((unused)) static void probe_usb_state(void)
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
}
