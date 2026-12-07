/*
 * PROBE=gpu (gauguin): stage 1 of Adreno 619 bring-up, results on screen.
 *
 * Ported from ios-flame's shim/gpuprobe.c stage 1 (Adreno 640, SM8150;
 * https://github.com/NWylynko/ios-flame, MIT). Powers only the GPU's CX
 * side (no GMU firmware, no GX rail):
 *
 *   GCC   gpu_cfg_ahb, ddrss_gpu_axi, gpu_memnoc_gfx, gpu_snoc_dvm_gfx
 *   GPUCC CX GDSC on, gmu_clk_src = XO (19.2 MHz), ahb, cxo, cx_gmu clocks
 *
 * then reads GMU registers, checks that the GMU's ITCM/DTCM take writes and
 * reads the Adreno SMMU's ID registers (does the hypervisor let us at it?).
 *
 * Lagoon (SM7225) addresses from the stock DT: GPU 0x3d00000 (GMU at
 * +0x6a000, same layout as SM8150), GPUCC 0x3d90000, Adreno SMMU
 * (kgsl-smmu-v2) 0x3d40000. GCC branches from Linux gcc-sm6350.c; GPUCC
 * offsets (gpucc-sm6350.c) are the same as SM8150's. GMU register offsets
 * are dword offsets from the GPU base (a6xx.xml), as in ios-flame.
 *
 * Stage 1b: the SH0 bus vote starts gpu_memnoc_gfx and gpu_snoc_dvm_gfx.
 * Stage 2 (gmu_boot): GMU cold boot, see below.
 *
 * Each step prints its label first: a hung bus access leaves that label as
 * the last line on screen.
 */
#include <stdint.h>
#include "console.h"
#include "gpuprobe.h"
#include "usbprobe.h"

#define GCC		0x00100000UL
#define GPUCC		0x03d90000UL
#define GPU		0x03d00000UL
#define GMU_REG(o)	(GPU + 4UL * (o))
#define SMMU		0x03d40000UL

#define GCC_GPU_CFG_AHB		0x45004
#define GCC_DDRSS_GPU_AXI	0x2d038
#define GCC_GPU_MEMNOC_GFX	0x4500c
#define GCC_GPU_SNOC_DVM_GFX	0x45014

#define GPUCC_CX_GDSCR	0x106c
#define GPUCC_GX_GDSCR	0x100c
#define GPUCC_GMU_RCG	0x1120
#define GPUCC_AHB	0x1078
#define GPUCC_CXO	0x109c
#define GPUCC_CX_GMU	0x1098

#define GMU_ITCM	0x1b400
#define GMU_DTCM	0x1c400
#define GMU_FW_VERSION	0x1d3f8
#define GMU_INIT_RESULT	0x1f81c
#define GMU_RPMH_STATE	0x1f8ec
#define GMU_GENERAL_7	0x1f9cc
#define GMU_CX_BUSY	0x23b0c

static inline uint32_t rd(uintptr_t a)
{
	uint32_t v = *(volatile uint32_t *)a;
	__asm__ volatile("dsb ld" ::: "memory");
	return v;
}

static inline void wr(uintptr_t a, uint32_t v)
{
	__asm__ volatile("dsb st" ::: "memory");
	*(volatile uint32_t *)a = v;
}

static uint64_t ticks(void)
{
	uint64_t t;
	__asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(t));
	return t;
}

static void spin_ms(unsigned ms)
{
	uint64_t end = ticks() + 19200ULL * ms;	/* 19.2 MHz counter */
	while (ticks() < end) {
	}
}

static int wait_bit(uintptr_t reg, uint32_t mask, int set, unsigned ms)
{
	for (unsigned i = 0; i <= ms; i++) {
		if (!!(rd(reg) & mask) == set)
			return 0;
		spin_ms(1);
	}
	return -1;
}

/* Enable a branch clock (bit 0), wait for CLK_OFF (bit 31) to clear. */
static void branch_on(const char *name, uintptr_t reg)
{
	wr(reg, rd(reg) | 1);
	int rc = wait_bit(reg, 1u << 31, 0, 10);
	con_hex2(name, "cbcr", rd(reg), "halted", rc ? 1 : 0);
}

/*
 * Stage 1b: gpu_memnoc_gfx and gpu_snoc_dvm_gfx stay halted with only the
 * CX side on. Their parents are bus clocks run by RPMh: vote the BCMs on
 * the GPU's path (stock DT bus topology: mas-qxm-gpu -> qns-llcc (SH0) ->
 * llcc-mc -> ebi (MC0, ACV); qns-gem-noc-snoc -> SN6/SN10) one step at a
 * time, re-enable both branches after each and show their state.
 */
static void clocks_after(const char *what)
{
	wr(GCC + GCC_GPU_MEMNOC_GFX, rd(GCC + GCC_GPU_MEMNOC_GFX) | 1);
	wr(GCC + GCC_GPU_SNOC_DVM_GFX, rd(GCC + GCC_GPU_SNOC_DVM_GFX) | 1);
	spin_ms(5);
	con_hex2(what, "memnoc", rd(GCC + GCC_GPU_MEMNOC_GFX), "snoc", rd(GCC + GCC_GPU_SNOC_DVM_GFX));
}

/* ---- stage 2: GMU cold boot (legacy A615/A630 family path) ----
 * Mainline a6xx_gmu.c (a6xx_gmu_rpmh_init, a6xx_gmu_fw_start/_fw_load,
 * a6xx_gmu_power_config, a6xx_gmu_start) for the A619 (gmu->legacy, HFI v1,
 * flat <= 32 KB firmware into ITCM, no icache/dcache windows), structured
 * after ios-flame's gmu_boot. Firmware: a619_gmu.bin from the phone's vendor
 * partition, embedded by gpufw.S at build time (never in git).
 */
#define SMMU_GR1	(SMMU + 0x1000)
#define SMMU_CB(n)	(SMMU + 0x8000 + 0x1000UL * (n))	/* numpage 8, 4K pages */
#define SMR(n)		(SMMU + 0x800 + 4 * (n))
#define S2CR(n)		(SMMU + 0xc00 + 4 * (n))
#define CBAR(n)		(SMMU_GR1 + 4 * (n))
#define CBA2R(n)	(SMMU_GR1 + 0x800 + 4 * (n))
#define CB_SCTLR	0x00
#define CB_TCR2		0x10
#define CB_TTBR0	0x20
#define CB_TCR		0x30
#define CB_MAIR0	0x38
#define CB_FSR		0x58
#define CB_FAR		0x60
#define CB_FSYNR0	0x68

#define GMU_SID		4		/* stock DT: gmu_user 4, gmu_kernel 5 */
#define GMU_SID_MASK	0x401

/* Scratch for page tables and GMU buffers: high DRAM the shim never uses. */
#define GMEM		0x1f0000000UL
#define GMEM_L1		(GMEM + 0x0000)
#define GMEM_L2_1	(GMEM + 0x2000)		/* VA 0x40000000-0x7fffffff */
#define GMEM_L3_6	(GMEM + 0x4000)		/* VA 0x60000000-0x601fffff */
#define GMEM_DUMMY	(GMEM + 0x90000)
#define GMEM_LOG	(GMEM + 0x91000)
#define GMEM_HFI	(GMEM + 0x95000)
#define GMEM_DEBUG	(GMEM + 0xa0000)
#define GMEM_SIZE	0x100000UL

#define VA_DUMMY	0x60000000u
#define VA_LOG		0x60001000u
#define VA_HFI		0x60005000u
#define VA_DEBUG	0x60010000u

#define RSCC		(0x03d6a000UL + 0x23000)	/* gmu->mmio + 0x23000 before A650 */
#define RSCC_REG(o)	(RSCC + 4UL * (o))
#define PDC		0x0b290000UL			/* stock DT kgsl_gmu_pdc_cfg */
#define PDC_REG(o)	(PDC + 4UL * (o))
#define PDC_SEQ		0x0b490000UL			/* kgsl_gmu_pdc_seq */
#define PDC_ADDR_OFF	0x300a0				/* a619 */

#define GMU_SYSRESET	0x1f800
#define GMU_BOOT_CFG	0x1f801
#define GMU_CM3_CFG	0x1f82d
#define GMU_PWRCOL_CTRL	0x1f8c0
#define GMU_RPMH_CTRL	0x1f8e8
#define GMU_CP_MSG	0x1f900
#define GMU_CP_RESP	0x1f901
#define GMU_HFI_CTRL	0x1f980
#define GMU_SFR_ADDR	0x1f982
#define GMU_QTBL_INFO	0x1f984
#define GMU_QTBL_ADDR	0x1f985
#define GMU_SYS_BUS	0x1f40f
#define GMU_ICACHE_CFG	0x1f400
#define GMU_DCACHE_CFG	0x1f401
#define GMU_RSCC_REQ	0x23b07
#define GMU_RSCC_ACK	0x23b08
#define GMU_FENCE0	0x23b11

#define A619_GMU_CHIPID	0x06019000	/* chip_id 0x06010900, GMU packing */

extern const uint8_t gmu_fw[], gmu_fw_end[];

static void zero32(uintptr_t pa, uint64_t size)
{
	for (uint64_t o = 0; o < size; o += 4)
		wr(pa + o, 0);
}

static void wr64(uintptr_t pa, uint64_t v)
{
	wr(pa, (uint32_t)v);
	wr(pa + 4, (uint32_t)(v >> 32));
}

/* Stage-1 4K pages: AF, inner shareable, AttrIndx 0, AP=01 (data only). */
static void map_pages(uintptr_t l3, uint32_t va, uintptr_t pa, uint32_t size)
{
	for (uint32_t o = 0; o < size; o += 0x1000) {
		uint32_t idx = ((va + o) >> 12) & 0x1ff;
		wr64(l3 + 8 * idx, (pa + o) | (1u << 10) | (3u << 8) | (1u << 6) | 3u);
	}
}

static int smmu_setup(void)
{
	int smr = -1, cb = -1;
	uint32_t used_cb = 0;
	for (int i = 0; i < 5; i++) {
		uint32_t m = rd(SMR(i)), c = rd(S2CR(i));
		if ((m >> 31) && ((c >> 16) & 3) == 0)
			used_cb |= 1u << (c & 0xff);
		if (smr < 0 && !(m >> 31))
			smr = i;
	}
	for (int i = 0; i < 5; i++) {
		if (cb < 0 && !(used_cb & (1u << i)) && !(rd(SMMU_CB(i) + CB_SCTLR) & 1))
			cb = i;
	}
	con_hex2("smmu smr/cb", "smr", (uint32_t)smr, "cb", (uint32_t)cb);
	if (smr < 0 || cb < 0)
		return -1;

	zero32(GMEM, GMEM_SIZE);
	wr64(GMEM_L1 + 8, GMEM_L2_1 | 3);
	wr64(GMEM_L2_1 + 8 * ((VA_DUMMY >> 21) & 0x1ff), GMEM_L3_6 | 3);
	map_pages(GMEM_L3_6, VA_DUMMY, GMEM_DUMMY, 0x1000);
	map_pages(GMEM_L3_6, VA_LOG, GMEM_LOG, 0x4000);
	map_pages(GMEM_L3_6, VA_HFI, GMEM_HFI, 0x4000);
	map_pages(GMEM_L3_6, VA_DEBUG, GMEM_DEBUG, 0x4000);

	uintptr_t c = SMMU_CB(cb);
	wr(c + CB_SCTLR, 0);
	wr(CBA2R(cb), 1);					/* AArch64 descriptors */
	wr(CBAR(cb), (1u << 16) | (0xfu << 12) | (3u << 8) | (cb + 1));	/* S1, S2 bypass, VMID */
	wr(c + CB_TCR2, 2);					/* 40-bit PA */
	wr64(c + CB_TTBR0, GMEM_L1);
	wr(c + CB_TCR, 32 | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23));
	wr(c + CB_MAIR0, 0x0000ff44);
	wr(c + CB_FSR, 0xffffffff);
	wr(c + CB_SCTLR, 1 | 2 | 4 | 0x20 | 0x40);		/* M TRE AFE CFRE CFIE */
	wr(SMMU + 0x68, 0);					/* TLBIALLNSNH */
	wr(SMMU + 0x70, 0);					/* TLBGSYNC */
	wait_bit(SMMU + 0x74, 1, 0, 10);
	wr(S2CR(smr), cb);
	wr(SMR(smr), (1u << 31) | (GMU_SID_MASK << 16) | GMU_SID);
	con_hex2("smmu now", "smr", rd(SMR(smr)), "sctlr", rd(c + CB_SCTLR));
	return cb;
}

static void rpmh_init(void)
{
	con_hex2("rscc", "status0", rd(RSCC_REG(0x0004)), "seqbusy", rd(RSCC_REG(0x0101)));
	wr(RSCC_REG(0x0004), 1u << 24);
	wr(RSCC_REG(0x000b), 1);
	wr(RSCC_REG(0x000e), 0);
	wr(RSCC_REG(0x000d), 0);
	wr(RSCC_REG(0x000e + 2), 0);
	wr(RSCC_REG(0x000d + 2), 0);
	wr(RSCC_REG(0x000e + 4), 0x80000000);
	wr(RSCC_REG(0x000d + 4), 0);
	wr(RSCC_REG(0x0100), 0);
	wr(RSCC_REG(0x0008), 0x4520);
	wr(RSCC_REG(0x0009), 0x4510);
	wr(RSCC_REG(0x000a), 0x4514);
	wr(RSCC_REG(0x0180), 0xa7a506a0);
	wr(RSCC_REG(0x0181), 0xa1e6a6e7);
	wr(RSCC_REG(0x0182), 0xa2e081e1);
	wr(RSCC_REG(0x0183), 0xe9a982e2);
	wr(RSCC_REG(0x0184), 0x0020e8a8);

	con_str("STEP", "pdc");
	con_hex2("pdc", "enable", rd(PDC_REG(0x1140)), "-", 0);
	wr(PDC_SEQ + 0, 0xfebea1e1);
	wr(PDC_SEQ + 4, 0xa5a4a3a2);
	wr(PDC_SEQ + 8, 0x8382a6e0);
	wr(PDC_SEQ + 12, 0xbce3e284);
	wr(PDC_SEQ + 16, 0x002081fc);

	wr(PDC_REG(0x1573), 7);
	wr(PDC_REG(0x1574), 0);
	wr(PDC_REG(0x1572), 0);
	wr(PDC_REG(0x1575), 0x10108);
	wr(PDC_REG(0x1576), 0x30010);
	wr(PDC_REG(0x1577), 1);
	wr(PDC_REG(0x1575 + 4), 0x10108);
	wr(PDC_REG(0x1576 + 4), 0x30000);
	wr(PDC_REG(0x1577 + 4), 0);
	wr(PDC_REG(0x1575 + 8), 0x10108);
	wr(PDC_REG(0x1576 + 8), PDC_ADDR_OFF);
	wr(PDC_REG(0x1577 + 8), 0);

	wr(PDC_REG(0x15d7), 7);
	wr(PDC_REG(0x15d8), 0);
	wr(PDC_REG(0x15d6), 0);
	wr(PDC_REG(0x15d9), 0x10108);
	wr(PDC_REG(0x15da), 0x30010);
	wr(PDC_REG(0x15db), 2);
	wr(PDC_REG(0x15d9 + 4), 0x10108);
	wr(PDC_REG(0x15da + 4), 0x30000);
	wr(PDC_REG(0x15db + 4), 2);			/* a618/a619: 2 */
	wr(PDC_REG(0x15d9 + 8), 0x10108);
	wr(PDC_REG(0x15da + 8), PDC_ADDR_OFF);
	wr(PDC_REG(0x15db + 8), 3);

	wr(PDC_REG(0x1148), 0);
	wr(PDC_REG(0x1140), 0x80000001);
}

static void hfi_table(void)
{
	/* Table header (6 dwords), then 3 queue headers (12 dwords each). */
	uintptr_t t = GMEM_HFI;
	wr(t + 0, 0);
	wr(t + 4, 6 * 4 + 3 * 12 * 4);
	wr(t + 8, 6);
	wr(t + 12, 12);
	wr(t + 16, 3);
	wr(t + 20, 3);
	for (int q = 0; q < 3; q++) {
		uintptr_t h = t + 24 + 48 * q;
		wr(h + 0, 1);					/* status */
		wr(h + 4, VA_HFI + 0x1000 * (q + 1));		/* iova */
		wr(h + 8, (10u << 8) | (uint32_t)q);		/* type: ids 0 1 2 */
		wr(h + 12, 0x1000 >> 2);
		wr(h + 24, 1);
		wr(h + 28, 1);
		wr(h + 32, 1);
	}
}

static void gmu_boot(void)
{
	uint32_t fwsize = (uint32_t)(gmu_fw_end - gmu_fw);
	con_hex2("gmu fw", "size", fwsize, "word0", fwsize >= 4 ? *(const uint32_t *)gmu_fw : 0);
	if (fwsize == 0 || fwsize > 0x8000 || (fwsize & 3)) {
		con_str("gmu fw", "BAD SIZE, stop");
		return;
	}
	con_str("STEP", "adreno smmu setup");
	int cb = smmu_setup();
	if (cb < 0)
		return;
	con_str("STEP", "rscc");
	rpmh_init();
	hfi_table();

	con_str("STEP", "rsc wake");
	wr(GMU_REG(GMU_GENERAL_7), 1);			/* TCM retention */
	wr(GMU_REG(GMU_RSCC_REQ), 1u << 1);
	int rc = wait_bit(GMU_REG(GMU_RSCC_ACK), 1u << 1, 1, 200);
	int rc2 = wait_bit(RSCC_REG(0x0101), 0xffffffff, 0, 10);
	wr(GMU_REG(GMU_RSCC_REQ), 0);
	con_hex2("rsc wake", "ack_to", rc ? 1 : 0, "busy_to", rc2 ? 1 : 0);
	con_hex2("rsc", "status0", rd(RSCC_REG(0x0004)), "pdc_en", rd(PDC_REG(0x1140)));

	con_str("STEP", "load fw into itcm");
	for (uint32_t o = 0; o < fwsize; o += 4)
		wr(GMU_REG(GMU_ITCM) + o, *(const uint32_t *)(gmu_fw + o));
	con_hex2("itcm[0]", "now", rd(GMU_REG(GMU_ITCM)), "itcm[1]", rd(GMU_REG(GMU_ITCM) + 4));

	wr(GMU_REG(GMU_INIT_RESULT), 0);
	wr(GMU_REG(GMU_BOOT_CFG), 2);
	wr(GMU_REG(GMU_QTBL_ADDR), VA_HFI);
	wr(GMU_REG(GMU_QTBL_INFO), 1);
	wr(GMU_REG(GMU_FENCE0), (1u << 31) | (0xau << 18) | 0xa0);
	wr(GMU_REG(GMU_CM3_CFG), 0x4052);
	wr(GMU_REG(GMU_SFR_ADDR), A619_GMU_CHIPID);
	wr(GMU_REG(GMU_CP_MSG), VA_LOG | (0x4000 / 0x1000 - 1));
	/* a6xx_gmu_power_config: no IFPC/SPTP idle, RPMh interface + votes on */
	wr(GMU_REG(GMU_SYS_BUS), 1);
	wr(GMU_REG(GMU_ICACHE_CFG), 1);
	wr(GMU_REG(GMU_DCACHE_CFG), 1);
	wr(GMU_REG(GMU_PWRCOL_CTRL), 0x9c40400);
	wr(GMU_REG(GMU_RPMH_CTRL), rd(GMU_REG(GMU_RPMH_CTRL)) |
	   1 | (1u << 4) | (1u << 8) | (1u << 9) | (1u << 10) | (1u << 11));

	con_str("STEP", "start cm3, wait init");
	wr(GMU_REG(GMU_SYSRESET), 1);
	wr(GMU_REG(GMU_CP_RESP), 0);
	wr(GMU_REG(GMU_SYSRESET), 0);
	uint32_t r = 0;
	int ok = 0;
	for (int i = 0; i < 2000; i++) {
		r = rd(GMU_REG(GMU_INIT_RESULT));
		if (r == 0xbabeface) {
			ok = 1;
			break;
		}
		spin_ms(1);
	}
	uintptr_t c = SMMU_CB(cb);
	con_hex2(ok ? "GMU BOOTED" : "gmu TIMEOUT", "init", r, "hfictl", rd(GMU_REG(GMU_HFI_CTRL)));
	con_hex2("gmu fw ver", "ver", rd(GMU_REG(GMU_FW_VERSION)), "gfsr", rd(SMMU + 0x48));
	con_hex2("cb fault", "fsr", rd(c + CB_FSR), "far", rd(c + CB_FAR));
	con_hex2("cb fault", "farhi", rd(c + CB_FAR + 4), "fsynr0", rd(c + CB_FSYNR0));
	con_hex2("gmu log", "w0", rd(GMEM_LOG), "w1", rd(GMEM_LOG + 4));
}

static void bus_votes(void)
{
	uint32_t sh0 = cmddb_find(0x00304853);	/* "SH0": starts memnoc + snoc_dvm (probe 1b) */
	rpmh_vote_bcm(sh0, 0, 0);
	clocks_after("after SH0");
}

void probe_gpu(void)
{
	branch_on("gcc gpu_cfg_ahb", GCC + GCC_GPU_CFG_AHB);
	branch_on("gcc ddrss_gpu_axi", GCC + GCC_DDRSS_GPU_AXI);
	branch_on("gcc gpu_memnoc_gfx", GCC + GCC_GPU_MEMNOC_GFX);
	branch_on("gcc gpu_snoc_dvm", GCC + GCC_GPU_SNOC_DVM_GFX);

	/* CX GDSC: clear SW_COLLAPSE (bit 0), wait for PWR_ON (bit 31). */
	uintptr_t gdsc = GPUCC + GPUCC_CX_GDSCR;
	wr(gdsc, rd(gdsc) & ~1u);
	int rc = wait_bit(gdsc, 1u << 31, 1, 100);
	con_hex2("cx gdsc", "reg", rd(gdsc), "timeout", rc ? 1 : 0);

	/* gmu_clk_src: source 0 (XO), divider 1 (HID 1), then update. */
	uintptr_t rcg = GPUCC + GPUCC_GMU_RCG;
	wr(rcg + 4, (rd(rcg + 4) & ~0x71fu) | 1u);
	wr(rcg, rd(rcg) | 1u);
	rc = wait_bit(rcg, 1, 0, 10);
	con_hex2("gmu rcg", "cmd", rd(rcg), "cfg", rd(rcg + 4));
	if (rc)
		con_str("gmu rcg", "UPDATE TIMEOUT");

	branch_on("gpucc ahb", GPUCC + GPUCC_AHB);
	branch_on("gpucc cxo", GPUCC + GPUCC_CXO);
	branch_on("gpucc cx_gmu", GPUCC + GPUCC_CX_GMU);


	/* ITCM/DTCM write test: proves the GMU's memories are reachable. */
	uintptr_t itcm = GMU_REG(GMU_ITCM), dtcm = GMU_REG(GMU_DTCM);
	uint32_t i0 = rd(itcm), d0 = rd(dtcm);
	wr(itcm, 0x464c414d);
	wr(dtcm, 0x45475055);
	con_hex2("itcm", "was", i0, "now", rd(itcm));
	con_hex2("dtcm", "was", d0, "now", rd(dtcm));

	con_hex2("smmu idr0/idr1", "idr0", rd(SMMU + 0x20), "idr1", rd(SMMU + 0x24));
	bus_votes();
	gmu_boot();
	con_str("DONE", "gpu probe finished");
}
