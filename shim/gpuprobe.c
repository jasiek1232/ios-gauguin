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
 * Stage 3 (gmu_hfi): HFI v1 handshake, DCVS to 253 MHz, OOB GPU_SET, then a
 * GPU register test if the GX GDSC came on.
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

static inline uint32_t rdn(uintptr_t a)	/* read without a barrier */
{
	return *(volatile uint32_t *)a;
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
#define GMU_SID_MASK	0x001	/* 4m: mask bit 10 is not implemented */

/*
 * Scratch for page tables and GMU buffers. 3r: below 4 GB (was 0x1_f0000000,
 * where every HFI start froze the bus): the second DRAM bank, 0xc0000000 +
 * 1 GB, past removed_region (0xc0000000 + 0x7b00000), like kgsl's low pool.
 */
#define GMEM		0xf0000000UL
#define GMEM_L1		(GMEM + 0x0000)
#define GMEM_L2_1	(GMEM + 0x2000)		/* VA 0x40000000-0x7fffffff */
#define GMEM_L3_6	(GMEM + 0x4000)		/* VA 0x60000000-0x601fffff */
#define GMEM_L2_0	(GMEM + 0x6000)		/* VA 0x00000000-0x3fffffff */
#define GMEM_L3_0	(GMEM + 0x8000)		/* VA 0x00000000-0x001fffff */
#define GMEM_ICACHE	(GMEM + 0x100000)
#define GMEM_DCACHE	(GMEM + 0x140000)
#define GMEM_DUMMY	(GMEM + 0x90000)
#define GMEM_LOG	(GMEM + 0x91000)
#define QHDR(q)		(GMEM_HFI + 24 + 48 * (q))
#define QDATA(q)	(GMEM_HFI + 0x1000 * ((q) + 1))
#define QSIZE		(0x1000 / 4)
#define GMEM_HFI	(GMEM + 0x95000)
#define GMEM_DEBUG	(GMEM + 0xa0000)
#define GMEM_SIZE	0x200000UL

/*
 * 4b: kgsl (this phone's own driver, gmu_vma_legacy) maps the GMU's
 * ICACHE and DCACHE regions for every non-A650 GPU, A619 included; mainline
 * Linux maps only a dummy page for the A630 family, which the probe copied.
 * The firmware is Xiaomi's kgsl-era build: map both like kgsl.
 */
#define VA_ICACHE	0x00004000u
#define VA_DCACHE	0x00044000u
#define CACHE_SIZE	0x3c000u		/* SZ_256K - SZ_16K */
#define VA_DUMMY	0x60000000u
/*
 * 4l had moved these to VA = PA (for an unmatched, bypassed stream); 4m/4n
 * made the SMR stick, so that is not needed. 4v: back in kgsl's NONCACHED
 * region. The GMU firmware dereferences
 * QTBL_ADDR from the Cortex-M3 itself (ldr r4, [r3, #8] at 0x19a8), and in
 * the M3 memory map 0xe0000000-0xffffffff is the private system region,
 * not external memory: 4l's VA = PA (0xf00xxxxx) could never be reached.
 */
#define VA_LOG		0x60001000u
#define VA_HFI		0x60005000u
#define VA_DEBUG	0x60010000u
#define VA_CP		0x60200000u	/* 5e: CP buffers, one 2 MB block */
#define CPMEM		0xf0800000UL	/* 2 MB past SCRATCH, free like GMEM */
#define GMEM_L2_3	(GMEM + 0xa000)		/* VA 0xc0000000-0xffffffff */
#define GMEM_L3_F0	(GMEM + 0xc000)		/* VA 0xf0000000-0xf01fffff */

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
#define GMU_FENCE_CTRL	0x23b10
#define GMU_FENCE_ST	0x23b13
#define GMU_HFI_CTRL_INIT	0x1f986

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

/*
 * 4o: 4n matched the GMU's stream to our tables and the chip still died;
 * before 4n every GMU access faulted (unmatched) and it died too. Map the
 * whole 4 GB GMU address space so nothing can fault: every address not
 * mapped for real lands in a 2 MB scratch area (VA bits 20:0 = offset).
 */
#define GMEM_L2_2	(GMEM + 0xe000)		/* VA 0x80000000-0xbfffffff */
#define SCRATCH		0xf0400000UL		/* 2 MB aligned, free */
#define DESC_ATTR	((1u << 10) | (3u << 8) | (1u << 6))

static void fill_l2_blocks(uintptr_t l2)
{
	for (int i = 0; i < 512; i++)
		wr64(l2 + 8 * i, SCRATCH | DESC_ATTR | 1u);
}

static void fill_l3_scratch(uintptr_t l3)
{
	for (int i = 0; i < 512; i++)
		wr64(l3 + 8 * i, (SCRATCH + 0x1000UL * i) | DESC_ATTR | 3u);
}

static uint32_t smr_want;
static int smmu_ok_smr;
static int smr_idx2;

/* The write order the stock driver's SMR probe leaves behind (4m, 4z). */
static void smr_program(int i, uint32_t sid, int cb)
{
	wr(SMR(i), 0x7fff);
	(void)rd(SMR(i));
	wr(SMR(i), 0x7fffu << 16);
	(void)rd(SMR(i));
	wr(SMR(i), sid);
	(void)rd(SMR(i));
	wr(SMR(i), (1u << 31) | sid);
	(void)rd(SMR(i));
	wr(S2CR(i), cb);
	con_hex2("5a smr", "smr", rd(SMR(i)), "s2cr", rd(S2CR(i)));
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

	/*
	 * 4z: programmed the 4m way (ID-only and mask-only writes first, then
	 * the ID, then VALID) the SMR keeps VALID through the S2CR and context
	 * bank setup, but a later write adding mask 0x001 is ignored: it
	 * matches stream 4 only. The stock DT gives the GMU streams 4
	 * (gmu_user) and 5 (gmu_kernel); mainline uses 5. 5a: one SMR per
	 * stream, no mask, both to our context bank.
	 */
	int smr2 = -1;
	for (int i = smr + 1; i < 5 && smr2 < 0; i++)
		if (!(rd(SMR(i)) >> 31))
			smr2 = i;
	if (smr2 < 0)
		return -1;
	smr_want = (1u << 31) | GMU_SID;
	smr_program(smr, GMU_SID, cb);
	smr_program(smr2, GMU_SID + 1, cb);
	smr_idx2 = smr2;

	zero32(GMEM, GMEM_SIZE);
	fill_l2_blocks(GMEM_L2_0);
	fill_l2_blocks(GMEM_L2_1);
	fill_l2_blocks(GMEM_L2_2);
	fill_l2_blocks(GMEM_L2_3);
	fill_l3_scratch(GMEM_L3_0);
	fill_l3_scratch(GMEM_L3_6);
	fill_l3_scratch(GMEM_L3_F0);
	wr64(GMEM_L1 + 0, GMEM_L2_0 | 3);
	wr64(GMEM_L1 + 16, GMEM_L2_2 | 3);
	wr64(GMEM_L1 + 24, GMEM_L2_3 | 3);
	wr64(GMEM_L1 + 8, GMEM_L2_1 | 3);
	wr64(GMEM_L2_1 + 8 * ((VA_DUMMY >> 21) & 0x1ff), GMEM_L3_6 | 3);
	map_pages(GMEM_L3_6, VA_DUMMY, GMEM_DUMMY, 0x1000);
	wr64(GMEM_L1 + 8 * 3, GMEM_L2_3 | 3);
	wr64(GMEM_L2_3 + 8 * ((GMEM >> 21) & 0x1ff), GMEM_L3_F0 | 3);
	map_pages(GMEM_L3_6, VA_LOG, GMEM_LOG, 0x4000);
	map_pages(GMEM_L3_6, VA_HFI, GMEM_HFI, 0x4000);
	map_pages(GMEM_L3_6, VA_DEBUG, GMEM_DEBUG, 0x4000);
	/* 5e: the GPU's streams share this context bank (bypass is refused) */
	wr64(GMEM_L2_1 + 8 * ((VA_CP >> 21) & 0x1ff), CPMEM | DESC_ATTR | 1u);
	wr64(GMEM_L1 + 0, GMEM_L2_0 | 3);
	wr64(GMEM_L2_0 + 0, GMEM_L3_0 | 3);
	map_pages(GMEM_L3_0, VA_ICACHE, GMEM_ICACHE, CACHE_SIZE);
	map_pages(GMEM_L3_0, VA_DCACHE, GMEM_DCACHE, CACHE_SIZE);

	uintptr_t c = SMMU_CB(cb);
	wr(c + CB_SCTLR, 0);
	wr(CBA2R(cb), 1);					/* AArch64 descriptors */
	wr(CBAR(cb), (1u << 16) | (0xfu << 12) | (3u << 8) | (cb + 1));	/* S1, S2 bypass, VMID */
	/*
	 * 4s: VAs at or above 0x80000000 (HFI queues, log: VA=PA at 0xf00xxxxx)
	 * failed to translate (PAR 0x203) while 0x4000 and 0x60000000 worked:
	 * without SEP the SMMU sign-extends from bit 31 into the disabled
	 * TTBR1 half. Stock arm_smmu_init_context_bank: SEP_UPSTREAM | AS.
	 */
	wr(c + CB_TCR2, 2 | (7u << 15) | (1u << 4));		/* 40-bit PA, SEP upstream, 16-bit ASID */
	wr64(c + CB_TTBR0, GMEM_L1);
	wr(c + CB_TCR, 32 | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23));
	wr(c + CB_MAIR0, 0x0000ff44);
	wr(c + CB_FSR, 0xffffffff);
	wr(c + CB_SCTLR, 1 | 2 | 4 | 0x20 | 0x40);		/* M TRE AFE CFRE CFIE */
	wr(SMMU + 0x68, 0);					/* TLBIALLNSNH */
	wr(SMMU + 0x70, 0);					/* TLBGSYNC */
	int sto = wait_bit(SMMU + 0x74, 1, 0, 10);
	con_hex2("i tlbgsync", "status", rd(SMMU + 0x74), "timeout", sto ? 1 : 0);
	/*
	 * 4m: an SMR takes a VALID value only after the stock driver's probe
	 * writes (arm_smmu_test_smr_masks: ID 0x7fff, then mask 0x7fff, no
	 * VALID); every earlier probe wrote VALID straight into a zero SMR and
	 * read back 0. Mask bit 10 does not exist here: 0x001 covers SIDs 4/5.
	 */
	/* 4z/5a: SMRs programmed before the context bank (start of smmu_setup). */
	con_hex2("5a after cb", "smr", rd(SMR(smr)), "smr2", rd(SMR(smr_idx2)));
	con_hex2("smmu now", "s2cr", rd(S2CR(smr)), "sctlr", rd(c + CB_SCTLR));
	smmu_ok_smr = (rd(SMR(smr)) >> 31) && (rd(SMR(smr_idx2)) >> 31);
	/*
	 * 4g: SMRs read 0 and ignore writes; S2CRs and CBARs take writes, and
	 * the bootloader left every S2CR as FAULT with USFCFG set. 4h: if the
	 * stream ID indexes the S2CRs directly, routing all five to our context
	 * bank routes the GMU's stream 4.
	 */
	/* 4i froze on an S2CR write here, with GX off. 4j routes them after GX is on. */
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
	static const uint32_t qid[3] = { 0, 4, 5 };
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
		wr(h + 8, (10u << 8) | qid[q]);			/* legacy GMU: ids 0 4 5 */
		wr(h + 12, 0x1000 >> 2);
		wr(h + 24, 1);
		wr(h + 28, 1);
		wr(h + 32, 1);
	}
}

static int gmu_cb;

/*
 * 4p flight recorder. The chip dies within 1 s of HFI_CTRL_INIT and the
 * screen keeps its last frame, so for 4 s after the write redraw a block
 * of status lines in place, reading one source per line, each tagged with
 * the loop count "it". In the frozen frame: "t ms" is how long the CPU
 * lived; a line whose "it" is one behind the line above it is the read
 * that never returned; the values show what the GMU had done by then.
 * Two lines below the block latch the first SMMU fault and HFI ready.
 */
#define FR_ROWS		14
static int fr_base;

static uint32_t log_sum(void)
{
	uint32_t s = 0;
	for (uintptr_t a = GMEM_LOG; a < GMEM_LOG + 0x4000; a += 4)
		s = s * 31 + rd(a);
	return s;
}

static void fr_line(int n, const char *label, uint32_t v, uint32_t it)
{
	con_at(fr_base + n);
	con_hex2(label, "v", v, "it", it);
}

static void flight_recorder(uint64_t t0, uint32_t limit_ms)
{
	uintptr_t c = SMMU_CB(gmu_cb);
	int fault = 0, ready = 0;
	for (uint32_t it = 1;; it++) {
		uint32_t ms = (uint32_t)((ticks() - t0) / 19200);
		if (ms >= limit_ms)
			break;
		fr_line(1, "t ms", ms, it);			/* CPU + screen only */
		fr_line(2, "log sum", log_sum(), it);		/* DDR: GMU log */
		fr_line(3, "q0 hdr", rd(QHDR(0)), it);		/* DDR: HFI queue */
		uint32_t fsr = rd(c + CB_FSR);
		fr_line(4, "cb fsr", fsr, it);			/* SMMU */
		fr_line(5, "cb far", rd(c + CB_FAR), it);
		uint32_t hfic = rd(GMU_REG(GMU_HFI_CTRL));
		fr_line(6, "hfi ctrl", hfic, it);		/* GMU */
		fr_line(7, "rpmh st", rd(GMU_REG(GMU_RPMH_STATE)), it);
		fr_line(8, "g2h", rd(GMU_REG(0x1f992)), it);	/* GMU2HOST_INTR_INFO */
		fr_line(9, "cx busy", rd(GMU_REG(GMU_CX_BUSY)), it);
		fr_line(10, "init res", rd(GMU_REG(GMU_INIT_RESULT)), it);
		fr_line(11, "gbif ack", rd(GPU + 4 * 0x3c46), it);	/* CX GBIF */
		/* FSR bits 10:9 are the syndrome format (0x400 = AArch64), not a fault */
		if ((fsr & ~0x600u) && !fault) {
			fault = 1;
			con_at(fr_base + 12);
			con_hex2("FAULT", "far", rd(c + CB_FAR), "ms", ms);
		}
		if ((hfic & 1) && !ready) {
			ready = 1;
			con_at(fr_base + 13);
			con_hex2("HFI READY", "ms", ms, "it", it);
		}
	}
}

#ifdef GPU_ATOS
static void __attribute__((noreturn)) report(int ok);

/*
 * 4s: 4r showed the HFI_CTRL_INIT write itself is fine (CM3 held in reset:
 * the chip lives); the firmware's reaction kills it, and its first job is
 * to read the queue table through the SMMU. 3j's translation test of that
 * address returned PAR 0x203 (bit 0 = fault), but it ran without the stock
 * driver's halt. Check translation with no GMU running at all:
 *   - walk our tables on the CPU and print each level's descriptor;
 *   - translate the same VAs with the SMMU the way the stock driver does
 *     (qsmmuv2_iova_to_phys_hard: halt, clear FSR, ATS1PR, poll ATSR,
 *     read PAR and FSR, resume).
 * Nothing is started, so the phone powers off after 20 s either way.
 */
static uint64_t rd64(uintptr_t a)
{
	return rd(a) | ((uint64_t)rd(a + 4) << 32);
}

static void sw_walk(const char *name, uint32_t va)
{
	uint64_t d1 = rd64(GMEM_L1 + 8 * ((va >> 30) & 3));
	uint64_t d2 = (d1 & 3) == 3 ? rd64((d1 & 0xfffffff000UL) + 8 * ((va >> 21) & 0x1ff)) : 0;
	uint64_t d3 = (d2 & 3) == 3 ? rd64((d2 & 0xfffffff000UL) + 8 * ((va >> 12) & 0x1ff)) : 0;
	con_hex2(name, "va", va, "l1", (uint32_t)d1);
	con_hex2(" sw", "l2", (uint32_t)d2, "l3", (uint32_t)d3);
}

static int hw_atos(uint32_t va)
{
	uintptr_t c = SMMU_CB(gmu_cb), mmc = SMMU + 0x6000;
	wr(mmc, rd(mmc) | (1u << 2));			/* LOCAL_HALT_REQ */
	int hto = wait_bit(mmc, 1u << 3, 1, 10);	/* IDLE */
	wr(c + 0x8, 1);				/* CB_RESUME: terminate */
	wr(c + CB_FSR, rd(c + CB_FSR));
	__asm__ volatile("dsb st; str %0, [%1]" :: "r"((uint64_t)va), "r"(c + 0x800) : "memory");
	int ato = wait_bit(c + 0x8f0, 1, 0, 50);
	uint32_t parlo = rd(c + 0x50), parhi = rd(c + 0x54), fsr = rd(c + CB_FSR);
	wr(mmc, rd(mmc) & ~(1u << 2));
	con_hex2(" hw", "par", parlo, "parhi", parhi);
	con_hex2(" hw", "fsr", fsr, "to", (uint32_t)((hto ? 0x10 : 0) | (ato ? 1 : 0)));
	return !ato && !(parlo & 1) && (parlo & 0xfffff000u) != 0;
}

static int atos_test(int cb)
{
	uintptr_t c = SMMU_CB(cb);
	con_hex2("4s cb", "sctlr", rd(c + CB_SCTLR), "tcr", rd(c + CB_TCR));
	con_hex2("4s cb", "ttbr0", rd(c + CB_TTBR0), "cbar", rd(CBAR(cb)));
	con_hex2("4s", "gbif ack", rd(GPU + 4 * 0x3c46), "mmc", rd(SMMU + 0x6000));
	/* no pointer tables here: the payload must have no absolute relocations */
	int ok = 1;
	sw_walk("hfi", VA_HFI);
	ok &= hw_atos(VA_HFI);
	sw_walk("log", VA_LOG);
	ok &= hw_atos(VA_LOG);
	sw_walk("icache", VA_ICACHE);
	ok &= hw_atos(VA_ICACHE);
	sw_walk("dummy", VA_DUMMY);
	ok &= hw_atos(VA_DUMMY);
	return ok;
}
#endif

static int gmu_boot(void)
{
	uint32_t fwsize = (uint32_t)(gmu_fw_end - gmu_fw);
	con_hex2("gmu fw", "size", fwsize, "word0", fwsize >= 4 ? *(const uint32_t *)gmu_fw : 0);
	if (fwsize == 0 || fwsize > 0x8000 || (fwsize & 3)) {
		con_str("gmu fw", "BAD SIZE, stop");
		return -1;
	}
#ifdef GPU_SMRDUMP
	/*
	 * 4c/4d hung reading sCR0 (SMMU+0x0), though IDRs, GFSR and SMRs read
	 * fine, and SMR writes read back 0. 4e: do what this phone's own driver
	 * (gauguin-r-oss arm-smmu.c, qsmmuv2_device_reset) does first: halt the
	 * micro-MMU (MICRO_MMU_CTRL at +0x6000: bit 2 LOCAL_HALT_REQ, bit 3
	 * IDLE), write the stock DT attach-impl-defs, resume; then sCR0 like
	 * arm_smmu_device_reset. Stops before the GMU.
	 */
	{
		static const uint32_t impl[][2] = {
			{ 0x6000, 0x2378 }, { 0x6060, 0x1055 }, { 0x678c, 0x08 },
			{ 0x6794, 0x28 }, { 0x6800, 0x06 }, { 0x6900, 0x3ff },
			{ 0x6924, 0x204 }, { 0x6928, 0x11000 }, { 0x6930, 0x800 },
			{ 0x6960, 0xffffffff }, { 0x6b64, 0x1a5551 }, { 0x6b68, 0x9a82a382 },
		};
		uintptr_t mmc = SMMU + 0x6000;
		con_str("e", "1 read micro_mmu_ctrl");
		con_hex2("e mmu_ctrl", "before", rd(mmc), "", 0);
		con_str("e", "2 halt");
		wr(mmc, rd(mmc) | (1u << 2));
		int to = wait_bit(mmc, 1u << 3, 1, 10);
		con_hex2("e halt", "ctrl", rd(mmc), "timeout", to ? 1 : 0);
		con_str("e", "3 impl defs");
		for (unsigned i = 0; i < sizeof(impl) / sizeof(impl[0]); i++)
			wr(SMMU + impl[i][0], impl[i][1]);
		wr(mmc, rd(mmc) & ~(1u << 2));
		con_hex2("e resumed", "ctrl", rd(mmc), "6060", rd(SMMU + 0x6060));
		con_str("e", "4 read scr0");
		uint32_t cr0 = rd(SMMU + 0x0);
		con_hex2("e scr0", "before", cr0, "", 0);
		/*
		 * 4e: sCR0 00200626 (CLIENTPD 0, USFCFG 1: unmatched streams
		 * fault), all SMRs 0, S2CRs 000200ff (FAULT), and an SMR write
		 * still reads back 0. 4f: which writes stick, and does the SMMU
		 * flag a configuration access fault (GFSR bit 5 CAF)?
		 */
		/*
		 * 4m: the stock driver's arm_smmu_test_smr_masks writes 0x7fff
		 * (ID only: no VALID, no mask) into the first free SMR and reads
		 * it back; a 0 there would make it reject the GMU's stream, so
		 * on stock that write sticks. All our writes had VALID (and most
		 * a mask) set. Repeat its test, then add one field at a time.
		 */
		static const uint32_t w[] = {
			0x00007fff,			/* ID only (stock test) */
			0x7fff0000,			/* mask only (stock test) */
			0x00000004,			/* ID 4 */
			0x80000004,			/* ID 4 + VALID */
			0x84010004,			/* ID 4, mask 0x401, VALID */
		};
		for (unsigned i = 0; i < sizeof(w) / sizeof(w[0]); i++) {
			con_hex2("m write smr0", "val", w[i], "", 0);
			wr(SMR(0), w[i]);
			con_hex2("m read smr0", "wrote", w[i], "read", rd(SMR(0)));
		}
		wr(SMR(0), 0);
		con_hex2("m smr0 cleared", "read", rd(SMR(0)), "", 0);
		con_str("DONE", "4m stop before gmu");
	}
	return -1;
#endif
	/* 4e: this phone's driver resets the micro-MMU and writes impl-defs first. */
	{
		static const uint32_t impl[][2] = {
			{ 0x6000, 0x2378 }, { 0x6060, 0x1055 }, { 0x678c, 0x08 },
			{ 0x6794, 0x28 }, { 0x6800, 0x06 }, { 0x6900, 0x3ff },
			{ 0x6924, 0x204 }, { 0x6928, 0x11000 }, { 0x6930, 0x800 },
			{ 0x6960, 0xffffffff }, { 0x6b64, 0x1a5551 }, { 0x6b68, 0x9a82a382 },
		};
		uintptr_t mmc = SMMU + 0x6000;
		wr(mmc, rd(mmc) | (1u << 2));
		wait_bit(mmc, 1u << 3, 1, 10);
		for (unsigned i = 0; i < sizeof(impl) / sizeof(impl[0]); i++)
			wr(SMMU + impl[i][0], impl[i][1]);
		wr(mmc, rd(mmc) & ~(1u << 2));
		con_hex2("h impl", "ctrl", rd(mmc), "scr0", rd(SMMU + 0x0));
	}
	con_str("STEP", "adreno smmu setup");
	int cb = smmu_setup();
	if (cb < 0)
		return -1;
	gmu_cb = cb;
#ifdef GPU_ATOS
	if (!smmu_ok_smr) {
		con_str("5a", "SMR not VALID: no GMU start. photo, off in 20 s");
		spin_ms(20000);
		report(1);
	}
	if (!atos_test(cb)) {
		con_str("4t", "translation FAILED: photo now, off in 20 s");
		spin_ms(20000);
		report(1);
	}
	con_str("4t", "all translated: continuing to HFI start");
	/*
	 * 4u: GBIF_HALT_ACK reads 3 (client + arbiter halted) from power-up
	 * on, even after HALT is cleared. Does it follow HALT at all? (CM3 not
	 * started yet, GX off: CX-side GBIF registers only.)
	 */
	{
		uintptr_t h = GPU + 4 * 0x3c45, a = GPU + 4 * 0x3c46;
		static const uint32_t seq[4] = { 0, 1, 3, 0 };
		con_hex2("4u gbif", "halt", rd(h), "ack", rd(a));
		for (int i = 0; i < 4; i++) {
			wr(h, seq[i]);
			spin_ms(2);
			con_hex2("4u gbif", "wrote", seq[i], "ack", rd(a));
		}
	}
#endif
	con_str("STEP", "rscc");
	rpmh_init();
	hfi_table();

	/* Cold boot: no RSC wake (Linux only does it when PDC_SLEEP is set). */
	wr(GMU_REG(GMU_GENERAL_7), 1);			/* TCM retention */

	con_str("STEP", "load fw into itcm");
	for (uint32_t o = 0; o < fwsize; o += 4)
		wr(GMU_REG(GMU_ITCM) + o, *(const uint32_t *)(gmu_fw + o));
	con_hex2("itcm[0]", "now", rd(GMU_REG(GMU_ITCM)), "itcm[1]", rd(GMU_REG(GMU_ITCM) + 4));

	wr(GMU_REG(GMU_INIT_RESULT), 0);
	wr(GMU_REG(GMU_BOOT_CFG), 2);
	wr(GMU_REG(GMU_QTBL_ADDR), VA_HFI);
	/*
	 * 4w: firmware 0x226c waits for QTBL_INFO != 0 after HFI_CTRL_INIT,
	 * before it touches memory; keep it 0 so the HFI start can be split.
	 */
	wr(GMU_REG(GMU_QTBL_INFO), 0);
	/* 4u: stock kgsl GMU_FENCE_RANGE_MASK (mainline uses 0xa << 18 | 0xa0) */
	wr(GMU_REG(GMU_FENCE0), (1u << 31) | ((0xau << 2) << 18) | 0x8a0);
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
	con_hex2("fence", "ctrl", rd(GMU_REG(GMU_FENCE_CTRL)), "status", rd(GMU_REG(GMU_FENCE_ST)));
	/*
	 * 3j: SMMU address translation op (ATS1PR) for VA_HFI from the CPU:
	 * does the SMMU's page-table walk to our tables complete?
	 */
	{
		uintptr_t cc = SMMU_CB(cb);
		con_str("3j", "atos va_hfi (smmu table walk)");
		wr64(cc + 0x800, VA_HFI);
		int to = wait_bit(cc + 0x8f0, 1, 0, 100);
		con_hex2(" atos", "par", rd(cc + 0x50), "parhi", rd(cc + 0x54));
		con_hex2(" atos", "timeout", to ? 1 : 0, "want", (uint32_t)GMEM_HFI);
	}
	/*
	 * 3m: kgsl's a6xx_gmu_start clears GBIF_HALT before releasing the CM3
	 * ("may have asserted gbif halt ... not cleared if the gdsc was not
	 * reset"); Linux clears it too (a619 has a GBIF). 3i-3l: the GMU's
	 * first memory access after HFI start hangs without an SMMU fault.
	 */
	con_hex2("gbif", "halt", rd(GPU + 4 * 0x3c45), "ack", rd(GPU + 4 * 0x3c46));
	con_hex2("gbif", "cx_cfg", rd(GPU + 4 * 0x3c00), "qsb0", rd(GPU + 4 * 0x3c03));
	wr(GPU + 4 * 0x3c45, 0);
	con_hex2("gbif cleared", "halt", rd(GPU + 4 * 0x3c45), "ack", rd(GPU + 4 * 0x3c46));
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
	if (!ok) {
		con_hex2("cb fault", "fsr", rd(c + CB_FSR), "far", rd(c + CB_FAR));
		con_hex2("cb fault", "farhi", rd(c + CB_FAR + 4), "fsynr0", rd(c + CB_FSYNR0));
	}
	return ok ? 0 : -1;
}

/* ---- stage 3: HFI v1 (legacy GMU), DCVS, OOB GPU_SET ---- */

#define GMU_H2G_SET	0x1f994		/* HOST2GMU_INTR_SET */
#define GMU_G2H_INFO	0x1f992		/* GMU2HOST_INTR_INFO */
#define GMU_G2H_CLR	0x1f991		/* GMU2HOST_INTR_CLR */
#define GMU_DCVS_ACK	0x1cbfc
#define GMU_DCVS_PERF	0x1cbfd
#define GMU_DCVS_BW	0x1cbfe
#define GMU_DCVS_RET	0x1cbff
#define CMDDB		0x80860000UL
#define GMU_BOOT_SLUMBER	0x1cbf8
#define GMU_GX_VOTE_IDX	0x1cbf9
#define GMU_MX_VOTE_IDX	0x1cbfa
#define GMU_SPTPRAC_CTL	0x1a881		/* GX_SPTPRAC_POWER_CONTROL */
#define GMU_SPTPRAC_ST	0x1f8d0		/* SPTPRAC_PWR_CLK_STATUS */


/*
 * Lagoon GPU levels (stock DT speed-bin 0 / Linux sm6350.dtsi): RPMh level
 * per frequency; index 0 is "off", as in a6xx_gmu_build_freq_table.
 */
#define NGPU	8
static const uint32_t gpu_khz[NGPU] = { 0, 253000, 355000, 430000, 565000, 650000, 800000, 850000 };
static const uint32_t gpu_lvl[NGPU] = { 0, 64, 128, 192, 256, 320, 384, 416 };
static const uint32_t gmu_khz[2] = { 0, 200000 };
static const uint32_t gmu_lvl[2] = { 0, 48 };	/* MIN_SVS */

static uint32_t hfi_seq;
static uint32_t hfi_resp[4];

/* cmd-db aux data (u16 levels) for an id of up to 8 chars, e.g. "gfx.lvl". */
static int cmddb_aux(uint32_t id0, uint32_t id1, uintptr_t *aux, uint32_t *len)
{
	uintptr_t data = CMDDB + 144;
	for (int slv = 0; slv < 8; slv++) {
		uintptr_t h = CMDDB + 8 + 16 * slv;
		uint32_t w0 = rd(h), w1 = rd(h + 4);
		uint32_t hoff = w0 >> 16, doff = w1 & 0xffff, cnt = w1 >> 16;
		for (uint32_t e = 0; e < cnt && e < 512; e++) {
			uintptr_t ent = data + hoff + 24 * e;
			if (rd(ent) != id0 || rd(ent + 4) != id1)
				continue;
			uint32_t w5 = rd(ent + 20);
			*len = w5 & 0xffff;
			*aux = data + doff + (w5 >> 16);
			return 0;
		}
	}
	return -1;
}

static uint32_t aux16(uintptr_t aux, uint32_t i)
{
	return (rd(aux + 2 * (i & ~1u)) >> (16 * (i & 1))) & 0xffff;
}

#define ID_GFX	0x2e786667u, 0x006c766cu	/* "gfx.lvl" */
#define ID_CX	0x6c2e7863u, 0x00006c76u	/* "cx.lvl" */
#define ID_MX	0x6c2e786du, 0x00006c76u	/* "mx.lvl" */

/* a6xx_gmu_rpmh_arc_votes_init */
static int arc_votes(uint32_t *votes, const uint32_t *lvl, int n,
		     uint32_t p0, uint32_t p1, uint32_t s0, uint32_t s1)
{
	uintptr_t pri, sec;
	uint32_t plen, slen;
	if (cmddb_aux(p0, p1, &pri, &plen) || cmddb_aux(s0, s1, &sec, &slen))
		return -1;
	plen /= 2;
	slen /= 2;
	for (int i = 0; i < n; i++) {
		uint32_t pindex = 0, sindex = 0, j;
		for (j = 0; j < plen; j++)
			if (aux16(pri, j) >= lvl[i]) {
				pindex = j;
				break;
			}
		if (j == plen)
			return -2;
		for (j = 0; j < slen; j++) {
			if (aux16(sec, j) >= lvl[i]) {
				sindex = j;
				break;
			} else if (aux16(sec, j)) {
				sindex = j;
			}
		}
		votes[i] = (aux16(pri, pindex) << 16) | (sindex << 8) | pindex;
	}
	return 0;
}

/* a6xx_hfi_send_msg + a6xx_hfi_wait_for_ack. Returns the GMU's error code. */
static int hfi_send(uint32_t id, uint32_t *msg, uint32_t dwords)
{
	uint32_t seq = ++hfi_seq & 0xfff;
	msg[0] = (seq << 20) | (dwords << 8) | id;
	uintptr_t h = QHDR(0);
	uint32_t w = rd(h + 44);
	for (uint32_t i = 0; i < dwords; i++) {
		wr(QDATA(0) + 4 * w, msg[i]);
		w = (w + 1) % QSIZE;
	}
	/*
	 * 5c: no padding. This legacy GMU firmware's queue reader (0x2500)
	 * sets read = read + size, unaligned; 5b's 0xfafafafa pad after the
	 * 5-dword init was then read as a header, and a size-0 header hits
	 * its bkpt #0, so the GMU died after acking init.
	 */
	wr(h + 44, w);
	wr(GMU_REG(GMU_H2G_SET), 1);

	for (int t = 0; t < 1000; t++) {
		if (rd(GMU_REG(GMU_G2H_INFO)) & 1) {
			wr(GMU_REG(GMU_G2H_CLR), 1);
			uintptr_t rh = QHDR(1);
			while (rd(rh + 40) != rd(rh + 44)) {
				uint32_t r = rd(rh + 40), hdr = rd(QDATA(1) + 4 * r);
				uint32_t n = (hdr >> 8) & 0xff, buf[8] = { 0 };
				for (uint32_t i = 0; i < n; i++) {
					uint32_t v = rd(QDATA(1) + 4 * r);
					if (i < 8)
						buf[i] = v;
					r = (r + 1) % QSIZE;
				}
				wr(rh + 40, r);		/* 5c: replies are unpadded too */
				if ((hdr & 0xff) == 100) {	/* F2H error */
					con_hex2("hfi F2H ERROR", "code", buf[1], "p0", buf[2]);
					continue;
				}
				if ((buf[1] >> 20) == seq) {
					for (int i = 0; i < 4; i++)
						hfi_resp[i] = buf[3 + i];
					return (int)buf[2];
				}
			}
		}
		spin_ms(1);
	}
	con_hex2("hfi NO ACK", "id", id, "g2h", rd(GMU_REG(GMU_G2H_INFO)));
	return -1;
}

/* Legacy OOB: set bit, wait ack bit, ack it, then clear (a6xx_gmu_set/clear_oob). */
static int oob(const char *name, int set, int ack, int clear, int do_clear)
{
	wr(GMU_REG(GMU_H2G_SET), 1u << set);
	int rc = wait_bit(GMU_REG(GMU_G2H_INFO), 1u << ack, 1, 1000);
	wr(GMU_REG(GMU_G2H_CLR), 1u << ack);
	if (do_clear)
		wr(GMU_REG(GMU_H2G_SET), 1u << clear);
	con_hex2(name, "timeout", rc ? 1 : 0, "g2h", rd(GMU_REG(GMU_G2H_INFO)));
	return rc;
}

/*
 * 3s: a record in RAM that survives the reset. The screen stops changing
 * at the HFI start, but that may be the display losing its memory reads,
 * not the CPU stopping. Each step and each access around the HFI start
 * updates this record (Device memory, no cache to lose); the next boot of
 * this image finds the magic, prints the record, and stops.
 */
/* 3t: 0xf0f00000 did not survive; the high bank does (log probe), 3 copies */
static const uintptr_t crumb_at[3] = { 0x140000000UL, 0x1c0000000UL, 0x1f8000000UL };
#define CRUMB		crumb_at[0]
#define CRUMB_MAGIC	0x43555047u		/* "GPUC" */
#define CR_STEP		1	/* step counter */
#define CR_HB		2	/* heartbeat loop count after HFI_CTRL_INIT */
#define CR_AT		3	/* which access is about to happen */
#define CR_WITER	4	/* watch loop iterations done */
#define CR_V		5	/* 6 watch values, then far */
#define CR_N		12
static void crumb(int i, uint32_t v)
{
	for (int k = 0; k < 3; k++)
		wr(crumb_at[k] + 4 * i, v);
}
static uint32_t nstep;

/* Stage 3 step label, then a 2 s pause: the last label on a video before a reset. */
static void step(const char *s)
{
	crumb(CR_STEP, ++nstep);
	con_str("STEP", s);
	spin_ms(2000);
}

/*
 * Result signal, one bit per boot. 3u-3y used the IMEM restart reason +
 * PS_HOLD, but a control run (no GPU access, "fastboot" code) booted MIUI:
 * this phone ignores that code, so those results meant nothing.
 * 3z: ok = PSCI SYSTEM_OFF (the phone switches off, or shows the charging
 * screen on USB); fail = PSCI SYSTEM_RESET (boots MIUI, like any crash).
 */
static void psci(uint64_t fn)
{
	register uint64_t x0 __asm__("x0") = fn;
	register uint64_t x1 __asm__("x1") = 0;
	register uint64_t x2 __asm__("x2") = 0;
	register uint64_t x3 __asm__("x3") = 0;
	__asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) : : "memory");
}

static void __attribute__((noreturn)) report(int ok)
{
	psci(ok ? 0x84000008UL /* SYSTEM_OFF */ : 0x84000009UL /* SYSTEM_RESET */);
	wr(PSHOLD, 0);
	for (;;)
		;
}

/* 5b: keep the screen for the video before the verdict. */
static void __attribute__((noreturn)) hold_report(int ok)
{
	con_str("VERDICT", ok ? "OK: power off in 10 s" : "FAIL: reboot in 10 s");
	spin_ms(10000);
	report(ok);
}

/*
 * 5d: command processor (CP) bring-up, following mainline a6xx hw_init():
 * GPU stream (SID 0, stock DT gfx3d_user; 2 = gfx3d_secure) set to SMMU
 * bypass so GPU addresses are physical; minimal a619 init registers; SQE
 * microcode (a630_sqe.fw, skipping its first dword like adreno_fw_create_bo);
 * ring; CP_ME_INIT; the zap shader (a615_zap, PAS id 13, into the stock DT
 * region 0x8b715400) through the secure world's PIL calls; CP_SET_SECURE_MODE
 * 0; then a CP_MEM_WRITE and a CP register write as the proof.
 */
extern const uint8_t sqe_fw[], sqe_fw_end[], zap_mdt[], zap_mdt_end[], zap_b02[], zap_b02_end[];

#define GVA(pa)		((uint64_t)VA_CP + ((pa) - CPMEM))	/* GPU address */
#define CP_SQE_PA	(CPMEM + 0x00000)
#define CP_RING_PA	(CPMEM + 0x10000)	/* 32 KB */
#define CP_META_PA	(CPMEM + 0x20000)	/* zap metadata (mdt) */
#define CP_TEST_PA	(CPMEM + 0x30000)
/*
 * 5i: not pil_gpu_mem (0x8b715400): mem_setup there failed (rc ffcfffba)
 * with both 0x2000 and 0x1000. Nothing in the stock DT references that
 * region; the stock pil-tz-generic node for the zap has no memory-region,
 * so its loader takes ordinary kernel RAM. Use 1 MB-aligned RAM of ours.
 */
#define ZAP_PA		(CPMEM + 0x100000)
#define ZAP_SIZE	0x2000u
#define GPU_PAS_ID	13

#define GR(o)		(GPU + 4UL * (o))
#define R_CP_RB_BASE		0x800
#define R_CP_RB_CNTL		0x802
#define R_CP_RB_RPTR		0x806
#define R_CP_RB_WPTR		0x807
#define R_CP_SQE_CNTL		0x808
#define R_CP_HW_FAULT		0x821
#define R_CP_INT_STATUS		0x823
#define R_CP_PROTECT_STATUS	0x824
#define R_CP_SQE_INSTR_BASE	0x830
#define R_CP_ADDR_MODE_CNTL	0x842
#define R_CP_SCRATCH(n)		(0x883 + (n))
#define R_CP_ROQ_THRESHOLDS_1	0x8c1
#define R_CP_ROQ_THRESHOLDS_2	0x8c2
#define R_CP_MEM_POOL_SIZE	0x8c3
#define R_CP_AHB_CNTL		0x98d
#define R_RBBM_VBIF_QOS		0x010
#define R_RBBM_HANG_INT_CNTL	0x01f
#define R_RBBM_INT_0_STATUS	0x201
#define R_RBBM_STATUS		0x210
#define R_UCHE_ADDR_MODE	0xe00
#define R_UCHE_WRITE_RANGE_MAX	0xe05
#define R_UCHE_WRITE_THRU_BASE	0xe07
#define R_UCHE_TRAP_BASE	0xe09
#define R_UCHE_GMEM_MIN		0xe0b
#define R_UCHE_GMEM_MAX		0xe0d
#define R_UCHE_CACHE_WAYS	0xe17
#define R_UCHE_FILTER_CNTL	0xe18
#define R_UCHE_CLIENT_PF	0xe19
#define R_SECVID_TRUST_CNTL	0xf400
#define R_SECVID_TSB_BASE	0xf800
#define R_SECVID_TSB_SIZE	0xf802
#define R_SECVID_TSB_CNTL	0xf803
#define R_SECVID_TSB_ADDR_MODE	0xf810

#define CP_ME_INIT		0x48
#define CP_SET_SECURE_MODE	0x66
#define CP_MEM_WRITE		0x3d
#define CP_WAIT_FOR_IDLE	0x26

static void gw64(uint32_t o, uint64_t v)
{
	wr(GR(o), (uint32_t)v);
	wr(GR(o + 1), (uint32_t)(v >> 32));
}

static uint32_t pm4_parity(uint32_t v)
{
	return (0x9669 >> (0xf & (v ^ (v >> 4) ^ (v >> 8) ^ (v >> 12) ^ (v >> 16) ^
				  (v >> 20) ^ (v >> 24) ^ (v >> 28)))) & 1;
}

static uint32_t ring_w;

static void out(uint32_t v)
{
	wr(CP_RING_PA + 4 * ring_w, v);
	ring_w = (ring_w + 1) % (0x8000 / 4);
}

static void pkt7(uint32_t op, uint32_t cnt)
{
	out(0x70000000u | cnt | (pm4_parity(cnt) << 15) | ((op & 0x7f) << 16) | (pm4_parity(op) << 23));
}

static void pkt4(uint32_t reg, uint32_t cnt)
{
	out(0x40000000u | cnt | (pm4_parity(cnt) << 7) | ((reg & 0x3ffff) << 8) | (pm4_parity(reg) << 27));
}

static void cp_state(const char *label)
{
	con_hex2(label, "rptr", rd(GR(R_CP_RB_RPTR)), "wptr", ring_w);
	con_hex2(label, "rbbm st", rd(GR(R_RBBM_STATUS)), "int0", rd(GR(R_RBBM_INT_0_STATUS)));
	con_hex2(label, "hw fault", rd(GR(R_CP_HW_FAULT)), "cp int", rd(GR(R_CP_INT_STATUS)));
	con_hex2(label, "protect", rd(GR(R_CP_PROTECT_STATUS)), "smmu gfsr", rd(SMMU + 0x48));
}

/* a6xx_flush + a6xx_idle: hand the ring to the CP, wait for rptr == wptr. */
static int cp_kick(const char *label)
{
	wr(GR(R_CP_RB_WPTR), ring_w);
	for (int i = 0; i < 1000; i++) {
		if (rd(GR(R_CP_RB_RPTR)) == ring_w) {
			con_hex2(label, "idle ms", (uint32_t)i, "rbbm st", rd(GR(R_RBBM_STATUS)));
			return 0;
		}
		spin_ms(1);
	}
	cp_state(label);
	return -1;
}

/*
 * SCM (qcom_scm-smc.c): SMCCC std call, SMC64, owner SIP, fn (svc << 8) | cmd,
 * x1 = arginfo, x2.. = args. x0 = 1 (INTERRUPTED): call again with x0 = 1 and
 * the returned x6. x0 = -12 (EBUSY): retry after 30 ms.
 */
static int64_t scm_call(uint32_t svc, uint32_t cmd, uint32_t arginfo,
			uint64_t a, uint64_t b, uint64_t c, uint64_t *res1)
{
	const uint64_t fn = (1ULL << 30) | (2ULL << 24) | (svc << 8) | cmd;
	uint64_t r0 = 0, r1 = 0;
	for (int busy = 0; busy < 20; busy++) {
		uint64_t a0 = fn, a6 = 0;
		int loops = 0;
		do {
			register uint64_t x0 __asm__("x0") = a0;
			register uint64_t x1 __asm__("x1") = arginfo;
			register uint64_t x2 __asm__("x2") = a;
			register uint64_t x3 __asm__("x3") = b;
			register uint64_t x4 __asm__("x4") = c;
			register uint64_t x5 __asm__("x5") = 0;
			register uint64_t x6 __asm__("x6") = a6;
			register uint64_t x7 __asm__("x7") = 0;
			__asm__ volatile("smc #0"
					 : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
					 :
					 : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
			r0 = x0;
			r1 = x1;
			a6 = x6;
			if (r0 == 1)
				a0 = 1;
		} while (r0 == 1 && ++loops < 100000);
		if ((int64_t)r0 != -12)
			break;
		spin_ms(30);
	}
	if (res1)
		*res1 = r1;
	return (int64_t)r0;
}

#define SCM_SVC_PIL	2
#define SCM_ARGS1	1u
#define SCM_ARGS2_VAL_RW	(2u | (2u << 6))
#define SCM_ARGS3	3u

static void copy32(uintptr_t dst, const uint8_t *src, uint32_t bytes)
{
	for (uint32_t o = 0; o < bytes; o += 4) {
		uint32_t v = 0;
		for (uint32_t k = 0; k < 4 && o + k < bytes; k++)
			v |= (uint32_t)src[o + k] << (8 * k);
		wr(dst + o, v);
	}
}

/* mdt_loader: metadata = ELF header + phdrs + hash (here: the whole .mdt). */
static int zap_load(void)
{
	uint64_t r1 = 0;
	uint32_t mdt = (uint32_t)(zap_mdt_end - zap_mdt), b02 = (uint32_t)(zap_b02_end - zap_b02);
	con_hex2("zap fw", "mdt", mdt, "b02", b02);
	int64_t rc = scm_call(SCM_SVC_PIL, 7, SCM_ARGS1, GPU_PAS_ID, 0, 0, &r1);
	con_hex2("zap supported", "rc", (uint32_t)rc, "res", (uint32_t)r1);
	/*
	 * 5f: rc 0, res 0 ("not supported"). Mainline's zap loader never asks
	 * (adreno_gpu.c goes straight to qcom_mdt_load), so only report it.
	 */
	copy32(CP_META_PA, zap_mdt, mdt);
	rc = scm_call(SCM_SVC_PIL, 1, SCM_ARGS2_VAL_RW, GPU_PAS_ID, CP_META_PA, 0, &r1);
	con_hex2("zap init_image", "rc", (uint32_t)rc, "res", (uint32_t)r1);
	if (rc || r1)
		return -2;
	/*
	 * 5g: init_image rc 0 res 0 (metadata accepted), but mem_setup with the
	 * region size (0x2000) failed (rc ffcfffba). mdt_loader passes the
	 * image span: ALIGN(max paddr + memsz, 4K) - min paddr = 0x6000 - 0x5000.
	 */
	rc = scm_call(SCM_SVC_PIL, 2, SCM_ARGS3, GPU_PAS_ID, ZAP_PA, 0x1000, &r1);
	con_hex2("zap mem_setup", "rc", (uint32_t)rc, "res", (uint32_t)r1);
	if (rc || r1)
		return -3;
	/* one PT_LOAD segment, paddr 0x5000 = mem_reloc, so offset 0 */
	for (uint32_t o = 0; o < ZAP_SIZE; o += 4)
		wr(ZAP_PA + o, 0);
	copy32(ZAP_PA, zap_b02, b02);
	rc = scm_call(SCM_SVC_PIL, 5, SCM_ARGS1, GPU_PAS_ID, 0, 0, &r1);
	con_hex2("zap auth_reset", "rc", (uint32_t)rc, "res", (uint32_t)r1);
	return (rc || r1) ? -4 : 0;
}

/*
 * GPU streams 0 and 2 into our context bank. 5d: S2CR bypass (type 1) read
 * back as 00020000 (type 2, fault): this SMMU refuses bypass, and the CP's
 * first fetch at SQE start killed the chip.
 */
static int gpu_stream_cb(void)
{
	int done = 0;
	const uint32_t sids[2] = { 0, 2 };
	for (int s = 0; s < 2; s++) {
		int i;
		for (i = 0; i < 5; i++)
			if (!(rd(SMR(i)) >> 31))
				break;
		if (i == 5)
			break;
		wr(SMR(i), 0x7fff);
		(void)rd(SMR(i));
		wr(SMR(i), 0x7fffu << 16);
		(void)rd(SMR(i));
		wr(SMR(i), sids[s]);
		(void)rd(SMR(i));
		wr(SMR(i), (1u << 31) | sids[s]);
		(void)rd(SMR(i));
		wr(S2CR(i), (uint32_t)gmu_cb);
		con_hex2("5e gpu smr", "smr", rd(SMR(i)), "s2cr", rd(S2CR(i)));
		if (s == 0)
			done = ((rd(SMR(i)) >> 31) && rd(S2CR(i)) == (uint32_t)gmu_cb) ? 1 : 0;
	}
	/*
	 * 5e: stream 2 (stock gfx3d_secure) keeps S2CR 000200ff whatever we
	 * write (owned by the secure side); mainline maps only stream 0.
	 * 5f: require stream 0 only.
	 */
	return done ? 0 : -1;
}

static void __attribute__((noreturn)) cp_stage(void)
{
	step("5i cp: gpu streams -> gmu context bank");
	if (gpu_stream_cb())
		hold_report(0);
#ifdef GPU_ATOS
	int at = hw_atos(VA_CP);
	con_hex2("5e atos va_cp", "ok", (uint32_t)at, "want", (uint32_t)CPMEM);
	if (!at)
		hold_report(0);
#endif

	step("5i cp: init registers");
	wr(GR(R_SECVID_TSB_CNTL), 0);
	gw64(R_SECVID_TSB_BASE, 0);
	wr(GR(R_SECVID_TSB_SIZE), 0);
	wr(GR(R_CP_ADDR_MODE_CNTL), 1);
	wr(GR(R_UCHE_ADDR_MODE), 1);
	wr(GR(R_SECVID_TSB_ADDR_MODE), 1);
	wr(GR(R_RBBM_VBIF_QOS), 3);
	gw64(R_UCHE_WRITE_RANGE_MAX, 0x1fffffffff000ull + 0xfc0);
	gw64(R_UCHE_TRAP_BASE, 0x1fffffffff000ull);
	gw64(R_UCHE_WRITE_THRU_BASE, 0x1fffffffff000ull);
	gw64(R_UCHE_GMEM_MIN, 0x100000);
	gw64(R_UCHE_GMEM_MAX, 0x100000 + 0x80000 - 1);	/* a619: 512 KB GMEM */
	wr(GR(R_UCHE_FILTER_CNTL), 0x804);
	wr(GR(R_UCHE_CACHE_WAYS), 0x4);
	wr(GR(R_CP_ROQ_THRESHOLDS_2), 0x010000c0);
	wr(GR(R_CP_ROQ_THRESHOLDS_1), 0x8040362c);
	wr(GR(R_CP_MEM_POOL_SIZE), 128);
	wr(GR(R_CP_AHB_CNTL), 1);
	wr(GR(R_RBBM_HANG_INT_CNTL), (1u << 30) | 0x3fffff);
	wr(GR(R_UCHE_CLIENT_PF), (1u << 7) | 1);
	con_hex2("cp regs", "tsb cntl", rd(GR(R_SECVID_TSB_CNTL)), "trust", rd(GR(R_SECVID_TRUST_CNTL)));

	step("5i cp: sqe microcode + ring");
	uint32_t sqe = (uint32_t)(sqe_fw_end - sqe_fw);
	copy32(CP_SQE_PA, sqe_fw + 4, sqe - 4);
	con_hex2("sqe", "size", sqe, "ver word", rd(CP_SQE_PA));
	for (uint32_t o = 0; o < 0x8000; o += 4)
		wr(CP_RING_PA + o, 0);
	ring_w = 0;
	gw64(R_CP_SQE_INSTR_BASE, GVA(CP_SQE_PA));
	gw64(R_CP_RB_BASE, GVA(CP_RING_PA));
	wr(GR(R_CP_RB_CNTL), 12u | (2u << 8) | (1u << 27));	/* 32 KB, blk 32 B, no rptr update */
	con_hex2("ring", "base lo", rd(GR(R_CP_RB_BASE)), "cntl", rd(GR(R_CP_RB_CNTL)));

	step("5i cp: SQE_CNTL = 1 (start)");
	wr(GR(R_CP_SQE_CNTL), 1);
	spin_ms(5);
	cp_state("sqe on");

	step("5i cp: CP_ME_INIT");
	pkt7(CP_ME_INIT, 8);
	out(0x2f);
	out(0x3);
	out(0x20000000);
	out(0);
	out(0);
	out(0);
	out(0);
	out(0);
	if (cp_kick("me_init")) {
		con_str("5d", "CP_ME_INIT not consumed");
		hold_report(0);
	}

	step("5i cp: zap shader via TZ");
	int z = zap_load();
	con_hex2("zap", "result", (uint32_t)z, "trust", rd(GR(R_SECVID_TRUST_CNTL)));
	if (z)
		hold_report(0);

	step("5i cp: CP_SET_SECURE_MODE 0");
	pkt7(CP_SET_SECURE_MODE, 1);
	out(0);
	if (cp_kick("secure off"))
		hold_report(0);
	con_hex2("secure off", "trust", rd(GR(R_SECVID_TRUST_CNTL)), "", 0);

	step("5i cp: mem write + reg write");
	wr(CP_TEST_PA, 0);
	wr(GR(R_CP_SCRATCH(2)), 0);
	pkt7(CP_MEM_WRITE, 3);
	out((uint32_t)GVA(CP_TEST_PA));
	out((uint32_t)(GVA(CP_TEST_PA) >> 32));
	out(0xc0dec0de);
	pkt4(R_CP_SCRATCH(2), 1);
	out(0x5eed5eed);
	pkt7(CP_WAIT_FOR_IDLE, 0);
	int k = cp_kick("test");
	uint32_t m = rd(CP_TEST_PA), s = rd(GR(R_CP_SCRATCH(2)));
	con_hex2("CP RESULT", "mem", m, "scratch2", s);
	cp_state("end");
	hold_report(k == 0 && m == 0xc0dec0de && s == 0x5eed5eed);
}

static void gmu_hfi(void)
{
	static uint32_t msg[192];
	uint32_t gx[NGPU], cx[2];

	step("arc votes from cmd-db");
	int rc = arc_votes(gx, gpu_lvl, NGPU, ID_GFX, ID_MX);
	int rc2 = arc_votes(cx, gmu_lvl, 2, ID_CX, ID_MX);
	if (rc || rc2) {
		con_hex2("arc votes FAILED", "gx", (uint32_t)rc, "cx", (uint32_t)rc2);
		return;
	}
	con_hex2("votes", "gx253", gx[1], "gx850", gx[7]);
	con_hex2("votes", "cx200", cx[1], "gx565", gx[4]);

	/* State right after boot: bit 23 of g2h is CM3_FAULT. */
	con_hex2("after boot", "g2h", rd(GMU_REG(GMU_G2H_INFO)), "cbfsr", rd(SMMU_CB(gmu_cb) + CB_FSR));
	wr(GMU_REG(GMU_G2H_CLR), 0xffffffff);

	/* a6xx_gmu_fw_start, legacy: a6xx_gmu_gfx_rail_on (highest level) */
	step("gfx rail on (boot_slumber)");
	wr(GMU_REG(GMU_BOOT_SLUMBER), 0);
	wr(GMU_REG(GMU_GX_VOTE_IDX), gx[NGPU - 1] & 0xff);
	wr(GMU_REG(GMU_MX_VOTE_IDX), (gx[NGPU - 1] >> 8) & 0xff);
	if (oob("oob boot_slumber", 22, 30, 30, 0))
		return;

	/* a6xx_sptprac_enable */
	step("sptprac enable");
	wr(GMU_REG(GMU_SPTPRAC_CTL), 0x778000);
	int to = 1;
	for (int i = 0; i < 100 && to; i++) {
		if ((rd(GMU_REG(GMU_SPTPRAC_ST)) & 0x38) == 0x28)
			to = 0;
		else
			spin_ms(1);
	}
	con_hex2("sptprac", "status", rd(GMU_REG(GMU_SPTPRAC_ST)), "timeout", (uint32_t)to);

	/*
	 * 3n: 3m showed GBIF_HALT 0 but GBIF_HALT_ACK 3 (client + arbiter
	 * halted) even after clearing. Linux's hw_init also clears the GX-side
	 * RBBM_GBIF_HALT (0x16), after OOB GPU_SET. Do that before HFI start.
	 */
	/*
	 * 3n-3p asked for OOB GPU_SET here, before HFI: the CM3 faulted, with no
	 * SMMU fault. Linux sends GPU_SET only after HFI start and the perf
	 * table, so that order was the probe's mistake; dropped in 3q.
	 */
	step("clear rbbm gbif halt");
	con_hex2("gx", "gdsc", rd(GPUCC + GPUCC_GX_GDSCR), "gbif ack", rd(GPU + 4 * 0x3c46));
	if (!(rd(GPUCC + GPUCC_GX_GDSCR) & (1u << 31))) {
		con_str("gx", "GX OFF, not touching rbbm");
		return;
	}
	con_str("3n", "read rbbm gbif halt (gx reg)");
	con_hex2(" rbbm", "halt", rd(GPU + 4 * 0x16), "ack", rd(GPU + 4 * 0x17));
	wr(GPU + 4 * 0x16, 0);
	wr(GPU + 4 * 0x3c45, 0);
	spin_ms(1);
	con_hex2(" cleared", "rbbm ack", rd(GPU + 4 * 0x17), "gbif ack", rd(GPU + 4 * 0x3c46));

	/*
	 * Probe 3c reset the phone a few seconds after the BOOT_SLUMBER vote,
	 * during "hfi ctrl init". Wait 10 s here first: a reset in this loop
	 * means the GX/MX vote itself, not the HFI start.
	 */
	/* 3d: the vote is fine (10 s alive, GX GDSC on, RPMh state 0xf). */
	con_hex2("rpmh", "state", rd(GMU_REG(GMU_RPMH_STATE)), "gxgdsc", rd(GPUCC + GPUCC_GX_GDSCR));
	con_hex2("pre", "q0 st", rd(QHDR(0)), "q1 st", rd(QHDR(1)));

	/*
	 * 3d: the phone resets 2-4 s after HFI_CTRL_INIT. Poll every 100 ms
	 * and print a line whenever the GMU's state, the SMMU fault registers
	 * or the shared queue headers change, to see what happens first.
	 */
	/* 4j-4l routed all S2CRs, retried the SMR and cleared USFCFG here; 4n: stock setup only. */
	con_hex2("n smr0/1", "smr0", rd(SMR(0)), "smr1", rd(SMR(1)));
	step("hfi ctrl init + watch");
	/*
	 * 3f: the CPU stalled on this write (MMU off = Device-nGnRnE, the GMU
	 * never acked it). 3g: MMU on, device memory is Device-nGnRE, so the
	 * write can be acked early; read the rest without barriers.
	 */
	crumb(CR_AT, 0x100);			/* about to write HFI_CTRL_INIT */
	/*
	 * 4w: the GMU firmware's HFI start (disassembly of a619_gmu.bin):
	 * 0x22b4 waits for HFI_CTRL_INIT bit 0, 0x226c then waits for
	 * QTBL_INFO != 0, 0x19a0 reads the queue table through the SMMU,
	 * HFI_CTRL_STATUS = 1 (or 0xfe), then the firmware returns into its
	 * interrupt-driven wfi loop (0x1afc). QTBL_INFO is held at 0, so:
	 * C: HFI_CTRL_INIT only: the firmware stops at the QTBL_INFO wait
	 *    (no memory access, no interrupt loop yet).
	 * D: QTBL_INFO = 1: table read, status, interrupt loop.
	 */
	fr_base = con_row();
	if (con_rows_left() < FR_ROWS + 1)
		fr_base = 0;
	con_at(fr_base);
	con_str("fr A", "reads only                     ");
	flight_recorder(ticks(), 1000);
	con_at(fr_base);
	con_str("fr C", "HFI_CTRL_INIT (qtbl_info 0)... ");
	uint64_t t0 = ticks();
	wr(GMU_REG(GMU_HFI_CTRL_INIT), 1);
	con_at(fr_base);
	con_str("fr C", "write returned, fw at qtbl wait");
	flight_recorder(t0, 2000);
	con_at(fr_base);
	/*
	 * 4w: phase C lived 2 s, the QTBL_INFO = 1 write never returned: the
	 * firmware's first memory read (queue table) kills the chip. 4x: the
	 * same with QTBL_ADDR at an unmapped VA, so it is any GMU access.
	 */
	con_str("fr D", "QTBL_INFO = 1...               ");
	t0 = ticks();
	wr(GMU_REG(GMU_QTBL_INFO), 1);
	con_at(fr_base);
	con_str("fr D", "write returned                 ");
	flight_recorder(t0, 3000);
	con_at(fr_base);
	con_str("fr", "survived all phases            ");
	con_at(fr_base + FR_ROWS + 1);
	/*
	 * 3z rebooted (fail). 4a, first bisect step: is the CPU alive 1 s after
	 * the HFI start (no GMU or screen access)? Power off = alive.
	 */
#ifdef GPU_BISECT_ALIVE
	report(1);
#endif
	uint32_t hfic = 0;
	for (int i = 0; i < 100 && !(hfic & 1); i++) {
		hfic = rd(GMU_REG(GMU_HFI_CTRL));
		spin_ms(10);
	}
	/*
	 * 5a survived the HFI start (both GMU streams matched: hfi ctrl 1,
	 * HFI READY, log sum 3). 5b: run the rest on screen, holding each
	 * verdict 10 s for the video. OFF only if CP_SCRATCH0 reads back.
	 */
	con_hex2("5b hfi ctrl", "val", hfic, "", 0);
	if (!(hfic & 1))
		hold_report(0);

	step("hfi init");
	for (int i = 0; i < 192; i++)
		msg[i] = 0;
	msg[1] = 0;			/* seg_id */
	msg[2] = VA_DEBUG;
	msg[3] = 0x4000;
	msg[4] = 0;			/* GMU_COLD_BOOT */
	rc = hfi_send(0, msg, 5);
	con_hex2("hfi init", "rc", (uint32_t)rc, "seq", hfi_seq);
	if (rc)
		hold_report(0);

	msg[1] = (1u << 28) | (1u << 19) | (1u << 17);
	rc = hfi_send(1, msg, 2);
	con_hex2("hfi fw version", "rc", (uint32_t)rc, "ver", hfi_resp[0]);

	/* perf_table_v1: header, ngpu, ngmu, gx[16]{vote,freq}, cx[4]{vote,freq} */
	for (int i = 0; i < 192; i++)
		msg[i] = 0;
	msg[1] = NGPU;
	msg[2] = 2;
	for (int i = 0; i < NGPU; i++) {
		msg[3 + 2 * i] = gx[i];
		msg[4 + 2 * i] = gpu_khz[i];
	}
	for (int i = 0; i < 2; i++) {
		msg[35 + 2 * i] = cx[i];
		msg[36 + 2 * i] = gmu_khz[i];
	}
	int rp = hfi_send(4, msg, 43);

	/* bw table (a619_build_bw_table): 13 levels, 3 DDR cmds, 1 CNOC cmd */
	static const uint32_t ddr[13][3] = {
		{ 0x40000000, 0x40000000, 0x40000000 },
		{ 0x6000030c, 0x600000db, 0x60000008 },
		{ 0x60000618, 0x600001b6, 0x60000008 },
		{ 0x60000925, 0x60000291, 0x60000008 },
		{ 0x60000dc1, 0x600003dc, 0x60000008 },
		{ 0x600010ad, 0x600004ae, 0x60000008 },
		{ 0x600014c3, 0x600005d4, 0x60000008 },
		{ 0x6000176a, 0x60000693, 0x60000008 },
		{ 0x60001f01, 0x600008b5, 0x60000008 },
		{ 0x60002940, 0x60000b95, 0x60000008 },
		{ 0x60002f68, 0x60000d50, 0x60000008 },
		{ 0x60003700, 0x60000f71, 0x60000008 },
		{ 0x60003fce, 0x600011ea, 0x60000008 },
	};
	for (int i = 0; i < 192; i++)
		msg[i] = 0;
	msg[1] = 13;			/* bw_level_num */
	msg[2] = 1;			/* cnoc_cmds_num */
	msg[3] = 3;			/* ddr_cmds_num */
	msg[6] = 0x50054;		/* cnoc_cmds_addrs[0] */
	msg[12] = 0x40000000;		/* cnoc_cmds_data[0][0] */
	msg[24] = 0x50000;		/* ddr_cmds_addrs */
	msg[25] = 0x50004;
	msg[26] = 0x50080;
	for (int l = 0; l < 13; l++)
		for (int c = 0; c < 3; c++)
			msg[32 + 8 * l + c] = ddr[l][c];
	int rb = hfi_send(3, msg, 160);
	con_hex2("hfi tables", "perf", (uint32_t)rp, "bw", (uint32_t)rb);

	rc = hfi_send(5, msg, 1);	/* TEST: no more HFI until next boot */
	con_hex2("hfi test", "rc", (uint32_t)rc, "fw ver", rd(GMU_REG(GMU_FW_VERSION)));

	/* a6xx_gmu_set_freq, legacy path: 253 MHz (index 1), bw from table */
	step("dcvs 253 MHz");
	wr(GMU_REG(GMU_DCVS_ACK), 0);
	wr(GMU_REG(GMU_DCVS_PERF), (3u << 28) | 1);
	wr(GMU_REG(GMU_DCVS_BW), 0xff);
	oob("oob dcvs_set", 23, 31, 31, 1);
	con_hex2("dcvs", "return", rd(GMU_REG(GMU_DCVS_RET)), "rpmh", rd(GMU_REG(GMU_RPMH_STATE)));

	/* OOB GPU_SET (legacy bits 16/24): the GMU powers the GX side. Kept set. */
	step("oob gpu_set");
	oob("oob gpu_set", 16, 24, 24, 0);
	uint32_t gx_gdsc = rd(GPUCC + GPUCC_GX_GDSCR);
	con_hex2("gx gdsc", "reg", gx_gdsc, "rsc st0", rd(RSCC_REG(0x0004)));
	con_hex2("gmu log", "w4", rd(GMEM_LOG + 16), "w5", rd(GMEM_LOG + 20));
	con_hex2("cb fault", "fsr", rd(SMMU_CB(gmu_cb) + CB_FSR), "far", rd(SMMU_CB(gmu_cb) + CB_FAR));
	if (!(gx_gdsc & (1u << 31))) {
		con_str("gpu", "GX NOT POWERED, not touching gpu regs");
		hold_report(0);
	}
	step("gpu register test");
	con_hex2("gpu", "rbbm_stat", rd(GPU + 4 * 0x210), "cb fsr", rd(SMMU_CB(gmu_cb) + CB_FSR));
	wr(GPU + 4 * 0x883, 0x41445245);
	con_hex2("gpu", "scratch0", rd(GPU + 4 * 0x883), "want", 0x41445245);
	if (rd(GPU + 4 * 0x883) != 0x41445245)
		hold_report(0);
	cp_stage();
}

static void bus_votes(void)
{
	/*
	 * 3j: Linux votes the GPU's path to DDR (gfx-mem: qxm_gpu -> qns_llcc
	 * SH0 -> ebi MC0 + ACV) before starting the GMU. 3i showed the GMU's
	 * HFI start wedging the CPU's path to memory. Vote MC0/SH0/ACV with
	 * level 6 of Linux's a619 bw table (as the GMU itself would).
	 */
	uint32_t addr[3] = { cmddb_find(0x0030434d) /* MC0 */, cmddb_find(0x00304853) /* SH0 */,
			     cmddb_find(0x00564341) /* ACV */ };
	uint32_t data[3] = { 0x600014c3, 0x600005d4, 0x60000008 };
	con_hex2("bw vote", "mc0", addr[0], "acv", addr[2]);
	rpmh_write_bcm(addr, data);
	clocks_after("after bw vote");
}

void probe_gpu(void)
{
#ifdef GPU_CONTROL
	/* Control for the reboot signal: no GPU access, just ask for fastboot. */
	con_str("CONTROL", "no gpu access; POWER OFF in 5 s");
	con_str("CONTROL", "do not press any button");
	spin_ms(5000);
	report(1);
#endif
	for (int k = 0; k < 3; k++) {
		uintptr_t r = crumb_at[k];
		if (rd(r) != CRUMB_MAGIC)
			continue;
		con_hex2("3t", "RECORD FROM THE PREVIOUS RUN, copy", (uint32_t)k, "at", (uint32_t)(r >> 4));
		con_hex2("3t rec", "step", rd(r + 4 * CR_STEP), "heartbeat", rd(r + 4 * CR_HB));
		con_hex2("3t rec", "at", rd(r + 4 * CR_AT), "witer", rd(r + 4 * CR_WITER));
		con_hex2("3t rec", "hfic", rd(r + 4 * (CR_V + 0)), "g2h", rd(r + 4 * (CR_V + 1)));
		con_hex2("3t rec", "cbfsr", rd(r + 4 * (CR_V + 2)), "gfsr", rd(r + 4 * (CR_V + 3)));
		con_hex2("3t rec", "q0 rd", rd(r + 4 * (CR_V + 4)), "q1 wr", rd(r + 4 * (CR_V + 5)));
		con_hex2("3t rec", "far", rd(r + 4 * (CR_V + 6)), "", 0);
		for (int j = 0; j < 3; j++)
			wr(crumb_at[j], 0);
		con_str("3t", "record cleared; boot again to run the probe");
		return;
	}
	con_str("3t", "no record found: running the probe");
	for (int i = 1; i < CR_N; i++)
		crumb(i, 0);
	crumb(0, CRUMB_MAGIC);
	con_hex2("3t", "record at", (uint32_t)(CRUMB >> 4), "magic", rd(CRUMB));

	branch_on("gcc gpu_cfg_ahb", GCC + GCC_GPU_CFG_AHB);
	branch_on("gcc ddrss_gpu_axi", GCC + GCC_DDRSS_GPU_AXI);
	branch_on("gcc gpu_memnoc_gfx", GCC + GCC_GPU_MEMNOC_GFX);
	branch_on("gcc gpu_snoc_dvm", GCC + GCC_GPU_SNOC_DVM_GFX);

	/*
	 * 3q: GBIF_HALT_ACK reads 3 (client and arbiter halted) with HALT 0,
	 * and clearing HALT never drops it: the bootloader likely left CX on
	 * with the GBIF halted. Power-cycle the CX GDSC to reset the GBIF.
	 */
	uintptr_t gdsc = GPUCC + GPUCC_CX_GDSCR;
	con_hex2("q cx before", "gdsc", rd(gdsc), "hwctrl", rd(GPUCC + 0x1540));
	if (rd(gdsc) & (1u << 31))
		con_hex2("q gbif before", "halt", rd(GPU + 4 * 0x3c45), "ack", rd(GPU + 4 * 0x3c46));
	wr(gdsc, rd(gdsc) | 1u);
	int off = wait_bit(gdsc, 1u << 31, 0, 100);
	con_hex2("q cx collapse", "gdsc", rd(gdsc), "timeout", off ? 1 : 0);
	spin_ms(5);

	/* CX GDSC: clear SW_COLLAPSE (bit 0), wait for PWR_ON (bit 31). */
	wr(gdsc, rd(gdsc) & ~1u);
	int rc = wait_bit(gdsc, 1u << 31, 1, 100);
	con_hex2("cx gdsc", "reg", rd(gdsc), "timeout", rc ? 1 : 0);
	if (!rc)
		con_hex2("q gbif after", "halt", rd(GPU + 4 * 0x3c45), "ack", rd(GPU + 4 * 0x3c46));

	/*
	 * 3k: gmu_clk_src at 200 MHz like Linux and kgsl (it was XO): GPLL0
	 * main div (300 MHz, GCC vote 0x52008 bit 8; bit 7 = GPLL0 main) / 1.5:
	 * source 6, HID divider 2 (2 * 1.5 - 1), then update.
	 */
	wr(GCC + 0x52008, rd(GCC + 0x52008) | (1u << 7) | (1u << 8));
	spin_ms(1);
	uintptr_t rcg = GPUCC + GPUCC_GMU_RCG;
	wr(rcg + 4, (rd(rcg + 4) & ~0x71fu) | (6u << 8) | 2u);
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
	if (gmu_boot() == 0)
		gmu_hfi();
	con_str("DONE", "gpu probe finished");
}
