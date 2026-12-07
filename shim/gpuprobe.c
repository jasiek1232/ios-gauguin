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
 * Stage 1b (bus_votes) then votes the GPU path's RPMh BCMs one at a time.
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
	con_str("STEP", name);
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

static void bus_votes(void)
{
	uint32_t sh0 = cmddb_find(0x00304853);	/* "SH0" */
	uint32_t mc0 = cmddb_find(0x0030434d);	/* "MC0" */
	uint32_t sn6 = cmddb_find(0x00364e53);	/* "SN6" */
	uint32_t sn10 = cmddb_find(0x30314e53);	/* "SN10" */
	uint32_t sh2 = cmddb_find(0x00324853);	/* "SH2" */
	con_hex2("bcm SH0/MC0", "sh0", sh0, "mc0", mc0);
	con_hex2("bcm SN6/SN10", "sn6", sn6, "sn10", sn10);
	con_str("STEP", "vote SH0 (gem noc)");
	rpmh_vote_bcm(sh0, 0, 0);
	clocks_after("after SH0");
	con_str("STEP", "vote MC0 (ddr)");
	rpmh_vote_bcm(mc0, 0, 0);
	clocks_after("after MC0");
	con_str("STEP", "vote SN6 SN10 (snoc)");
	rpmh_vote_bcm(sn6, sn10, 0);
	clocks_after("after SN6/10");
	con_str("STEP", "vote SH2");
	rpmh_vote_bcm(sh2, 0, 0);
	clocks_after("after SH2");
}

void probe_gpu(void)
{
	branch_on("gcc gpu_cfg_ahb", GCC + GCC_GPU_CFG_AHB);
	branch_on("gcc ddrss_gpu_axi", GCC + GCC_DDRSS_GPU_AXI);
	branch_on("gcc gpu_memnoc_gfx", GCC + GCC_GPU_MEMNOC_GFX);
	branch_on("gcc gpu_snoc_dvm", GCC + GCC_GPU_SNOC_DVM_GFX);

	/* CX GDSC: clear SW_COLLAPSE (bit 0), wait for PWR_ON (bit 31). */
	con_str("STEP", "cx gdsc on");
	uintptr_t gdsc = GPUCC + GPUCC_CX_GDSCR;
	wr(gdsc, rd(gdsc) & ~1u);
	int rc = wait_bit(gdsc, 1u << 31, 1, 100);
	con_hex2("cx gdsc", "reg", rd(gdsc), "timeout", rc ? 1 : 0);

	/* gmu_clk_src: source 0 (XO), divider 1 (HID 1), then update. */
	con_str("STEP", "gmu rcg = xo");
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

	con_str("STEP", "gmu register reads");
	con_hex2("gmu fw/init", "fw", rd(GMU_REG(GMU_FW_VERSION)), "init", rd(GMU_REG(GMU_INIT_RESULT)));
	con_hex2("gmu rpmh/gen7", "rpmh", rd(GMU_REG(GMU_RPMH_STATE)), "gen7", rd(GMU_REG(GMU_GENERAL_7)));
	con_hex2("gmu cx_busy", "busy", rd(GMU_REG(GMU_CX_BUSY)), "-", 0);

	/* ITCM/DTCM write test: proves the GMU's memories are reachable. */
	con_str("STEP", "gmu itcm/dtcm write test");
	uintptr_t itcm = GMU_REG(GMU_ITCM), dtcm = GMU_REG(GMU_DTCM);
	uint32_t i0 = rd(itcm), d0 = rd(dtcm);
	wr(itcm, 0x464c414d);
	wr(dtcm, 0x45475055);
	con_hex2("itcm", "was", i0, "now", rd(itcm));
	con_hex2("dtcm", "was", d0, "now", rd(dtcm));
	con_str("want", "itcm 464c414d dtcm 45475055");

	con_str("STEP", "adreno smmu id regs");
	con_hex2("smmu cr0/idr0", "cr0", rd(SMMU + 0x0), "idr0", rd(SMMU + 0x20));
	con_hex2("smmu idr1/idr2", "idr1", rd(SMMU + 0x24), "idr2", rd(SMMU + 0x28));
	con_hex2("smmu idr7", "idr7", rd(SMMU + 0x3c), "-", 0);
	bus_votes();
	con_str("DONE", "gpu stage 1b finished");
}
