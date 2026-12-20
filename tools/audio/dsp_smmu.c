/*
 * The audio DSP's DMA streams in the apps SMMU (stock DT: fastrpc compute
 * banks iommus <&apps_smmu 0x1003 0x0>, 0x1004, 0x1005; audio ion 0x1001).
 *
 * fastrpc addresses are 32 bits (the session's bank number rides in bits
 * 32+), and our buffers (pm_alloc) lie above 4 GiB, so a translation-off
 * bank (wland's WLAN stream) does not do here. These streams get one
 * context bank with a stage-1 page table instead: AArch64 4 KiB granule,
 * T0SZ 32, so levels 1-3; IOVA window 0x80000000 + 64 MiB (the stock pool
 * starts there), mapped as we hand buffers out. Faults terminate (no
 * stall) and are reported by dsp_smmu_check().
 */
#include <stdio.h>
#include <string.h>
#include "dsp_smmu.h"
#include "pmem.h"

#define SMMU_PA		0x15000000ull
#define SMMU_SIZE	0x00100000u
#define CB_CBAR		0x0001f000u	/* S1 translation, S2 bypass, as ABL's banks */
#define CB_CBA2R	0x00000001u	/* AArch64 */
#define CB_SCTLR	0x00000067u	/* CFIE | CFRE | AFE | TRE | M */
#define CB_TCR		0x00800020u	/* EPD1, TG0 4K, walks non-cacheable, T0SZ 32 */
#define CB_MAIR0	0x0004ff44u	/* attr0 normal non-cacheable, 1 write-back, 2 device */

#define IOVA_BASE	0x80000000u
#define IOVA_SIZE	(64u << 20)
#define N_L3		(IOVA_SIZE >> 21)	/* one level-3 table per 2 MiB */
#define PTE_TABLE	3ull
#define PTE_PAGE	(3ull | (1ull << 6) | (1ull << 10) | (1ull << 11))	/* AP EL0 rw, AF, nG, attr 0 */

static uint64_t smmu = SMMU_PA, cbp, gr1, tables;	/* tables: L1, L2, then N_L3 level-3 tables */
static uint32_t psize, cb = 0xffffffffu, next_iova = IOVA_BASE, faults;
static int smr_of[8], nsids;
static uint64_t allocs[48];	/* pmem keeps buffers past our exit: dsp_smmu_shutdown frees them */
static int nallocs;

static int sid_match(uint32_t smr, uint32_t sid)
{
	uint32_t id = smr & 0x7fff, m = (smr >> 16) & 0x7fff;
	return ((id ^ sid) & ~m & 0x7fff) == 0;
}

static void tlb_sync(void)
{
	wr32(cbp + 0x610, cb);		/* TLBIASID */
	wr32(cbp + 0x7f0, 0);		/* TLBSYNC */
	for (int i = 0; i < 1000 && (rd32(cbp + 0x7f4) & 1); i++)
		delay_ms(1);
}

int dsp_smmu_init(const uint16_t *sids, int n)
{
	uint32_t id0 = rd32(smmu + 0x20), id1 = rd32(smmu + 0x24), id2 = rd32(smmu + 0x28);
	uint32_t nsmr = id0 & 0xff, ncb = id1 & 0xff;
	psize = (id1 >> 31) ? 0x10000 : 0x1000;
	uint32_t npage = 1u << (((id1 >> 28) & 7) + 1);
	uint64_t used[4] = { 0 };
	int found[8] = { -1, -1, -1, -1, -1, -1, -1, -1 };

	if (n > 8)
		return -1;
	printf("dsp-smmu: sCR0 %08x ID0 %08x ID1 %08x ID2 %08x: %u SMRs, %u banks\n", rd32(smmu), id0, id1, id2, nsmr, ncb);
	for (uint32_t i = 0; i < nsmr && i < 128; i++) {
		uint32_t smr = rd32(smmu + 0x800 + 4 * i), s2cr = rd32(smmu + 0xc00 + 4 * i);
		if (!(smr >> 31))
			continue;
		if (((s2cr >> 16) & 3) == 0)
			used[(s2cr & 0xff) / 64] |= 1ull << ((s2cr & 0xff) % 64);
		for (int k = 0; k < n; k++)
			if (sid_match(smr, sids[k])) {
				printf("dsp-smmu: SMR%u %08x already matches %#x: S2CR %08x\n", i, smr, sids[k], s2cr);
				found[k] = (int)i;
			}
	}
	for (int k = 0; k < n; k++)
		if (found[k] >= 0) {
			/* ours from an earlier run (exactly this stream, no mask): reuse its bank; anything else
			 * belongs to someone else, whose bank we must not rewrite */
			uint32_t smr = rd32(smmu + 0x800 + 4 * (uint32_t)found[k]);
			uint32_t s2cr = rd32(smmu + 0xc00 + 4 * (uint32_t)found[k]);
			if (smr != ((1u << 31) | sids[k]) || (((s2cr >> 16) & 3) != 0 && ((s2cr >> 16) & 3) != 2) ||
			    (cb != 0xffffffffu && cb != (s2cr & 0xff))) {
				printf("dsp-smmu: stream %#x is already matched by SMR %08x (S2CR %08x): not ours, giving up\n",
				       sids[k], smr, s2cr);
				return -1;
			}
			cb = s2cr & 0xff;
		}
	if (cb == 0xffffffffu) {
		for (uint32_t c = 0; c < ncb && c < 256; c++) {
			uint64_t p = smmu + (uint64_t)npage * psize + (uint64_t)c * psize;
			if (!(used[c / 64] & (1ull << (c % 64))) && !(rd32(p) & 1) && rd32(smmu + psize + 4 * c) == 0) {
				cb = c;
				break;
			}
		}
		if (cb == 0xffffffffu) {
			printf("dsp-smmu: no free bank\n");
			return -1;
		}
	}
	gr1 = smmu + psize;
	cbp = smmu + (uint64_t)npage * psize + (uint64_t)cb * psize;
	if ((uint64_t)(npage + cb + 1) * psize > SMMU_SIZE)
		return -1;

	/* page tables: zeroed by pm_alloc; L1[2] -> L2 (IOVA 0x80000000-0xbfffffff), L2[0..N_L3) -> L3 tables */
	tables = pm_alloc((2 + N_L3) * 4096ull, 4096);
	if (!tables)
		return -1;
	allocs[nallocs++] = tables;
	uint64_t l1 = tables, l2 = tables + 4096;
	uint64_t d = l2 | PTE_TABLE;
	pm_wr(l1 + 8 * (IOVA_BASE >> 30), &d, 8);
	for (uint32_t i = 0; i < N_L3; i++) {
		d = (tables + 4096ull * (2 + i)) | PTE_TABLE;
		pm_wr(l2 + 8 * (((IOVA_BASE >> 21) & 511) + i), &d, 8);
	}

	uint32_t oas = (id2 >> 4) & 0xf;
	wr32(cbp, 0);					/* SCTLR: off while we set it up */
	wr32(cbp + 0x58, 0xffffffff);			/* FSR: clear */
	wr64(cbp + 0x20, l1 | ((uint64_t)cb << 48));	/* TTBR0, ASID = bank */
	wr64(cbp + 0x28, 0);				/* TTBR1 */
	wr32(cbp + 0x10, (oas > 5 ? 5 : oas) | (7u << 15));	/* TCR2: PASize from IDR2.OAS, SEP upstream */
	wr32(cbp + 0x30, CB_TCR);
	wr32(cbp + 0x38, CB_MAIR0);
	wr32(cbp + 0x3c, 0);
	wr32(gr1 + 0x800 + 4 * cb, CB_CBA2R);
	wr32(gr1 + 4 * cb, CB_CBAR);
	tlb_sync();
	wr32(cbp, CB_SCTLR);				/* SCTLR last */

	for (int k = 0; k < n; k++) {
		if (found[k] >= 0) {
			wr32(smmu + 0xc00 + 4 * (uint32_t)found[k], cb);	/* translate again (after a shutdown) */
			continue;
		}
		int slot = -1;
		for (uint32_t i = 0; i < nsmr && i < 128; i++)
			if (!(rd32(smmu + 0x800 + 4 * i) >> 31)) {
				slot = (int)i;
				break;
			}
		if (slot < 0) {
			printf("dsp-smmu: no free SMR for %#x\n", sids[k]);
			return -1;
		}
		wr32(smmu + 0xc00 + 4 * (uint32_t)slot, cb);	/* S2CR: translate through the bank */
		wr32(smmu + 0x800 + 4 * (uint32_t)slot, (1u << 31) | sids[k]);	/* SMR valid last */
		found[k] = slot;
	}
	wr32(smmu + 0x70, 0);				/* sTLBGSYNC */
	for (int i = 0; i < 1000 && (rd32(smmu + 0x74) & 1); i++)
		delay_ms(1);
	nsids = n;
	memcpy(smr_of, found, sizeof(int) * (size_t)n);
	for (int k = 0; k < n; k++)
		printf("dsp-smmu: stream %#x -> SMR%d %08x S2CR %08x\n", sids[k], found[k],
		       rd32(smmu + 0x800 + 4 * (uint32_t)found[k]), rd32(smmu + 0xc00 + 4 * (uint32_t)found[k]));
	printf("dsp-smmu: CB%u SCTLR %08x TCR %08x TCR2 %08x TTBR0 %08x%08x CBAR %08x, IOVA %#x + %u MiB\n", cb,
	       rd32(cbp), rd32(cbp + 0x30), rd32(cbp + 0x10), rd32(cbp + 0x24), rd32(cbp + 0x20), rd32(gr1 + 4 * cb),
	       IOVA_BASE, IOVA_SIZE >> 20);
	return rd32(cbp) == CB_SCTLR ? 0 : -1;
}

uint32_t dsp_dma_alloc(uint32_t size, uint64_t *pa_out)
{
	size = (size + 4095) & ~4095u;
	if (cb == 0xffffffffu || size == 0 || next_iova - IOVA_BASE + size > IOVA_SIZE)
		return 0;
	if (nallocs >= (int)(sizeof(allocs) / sizeof(allocs[0])))
		return 0;
	uint64_t pa = pm_alloc(size, 4096);
	if (!pa)
		return 0;
	allocs[nallocs++] = pa;
	uint32_t iova = next_iova;
	for (uint32_t off = 0; off < size; off += 4096) {
		uint32_t i = (iova + off - IOVA_BASE) >> 12;	/* page index in the window */
		uint64_t d = (pa + off) | PTE_PAGE;
		pm_wr(tables + 4096ull * (2 + (i >> 9)) + 8 * (i & 511), &d, 8);
	}
	next_iova += size;
	tlb_sync();
	if (pa_out)
		*pa_out = pa;
	return iova;
}

int dsp_smmu_check(void)
{
	if (cb == 0xffffffffu)
		return 0;
	uint32_t fsr = rd32(cbp + 0x58);
	if (!(fsr & 0x1fe))
		return 0;
	uint32_t far_lo = rd32(cbp + 0x60), far_hi = rd32(cbp + 0x64), fsynr0 = rd32(cbp + 0x68);
	uint32_t frsynra = rd32(gr1 + 0x400 + 4 * cb);
	if (faults++ < 20)
		printf("dsp-smmu: FAULT FSR %08x FAR %08x%08x FSYNR0 %08x stream %#x\n", fsr, far_hi, far_lo, fsynr0,
		       frsynra & 0xffff);
	wr32(cbp + 0x58, fsr);
	return 1;
}

/* the streams fault from now on, then our memory goes back: the DSP must not reach it once freed */
void dsp_smmu_shutdown(void)
{
	if (cb == 0xffffffffu)
		return;
	for (int k = 0; k < nsids; k++)
		wr32(smmu + 0xc00 + 4 * (uint32_t)smr_of[k], (2u << 16) | cb);	/* S2CR type fault */
	wr32(smmu + 0x70, 0);
	for (int i = 0; i < 1000 && (rd32(smmu + 0x74) & 1); i++)
		delay_ms(1);
	tlb_sync();
	for (int i = 0; i < nallocs; i++)
		pm_free(allocs[i]);
	printf("dsp-smmu: streams fault now, %d buffers freed\n", nallocs);
	nallocs = 0;
	cb = 0xffffffffu;
}
