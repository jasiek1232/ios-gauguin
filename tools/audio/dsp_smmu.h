/* The audio DSP's streams in the apps SMMU: one page-table bank (dsp_smmu.c). */
#ifndef DSP_SMMU_H
#define DSP_SMMU_H
#include <stdint.h>

int dsp_smmu_init(const uint16_t *sids, int n);		/* 0 = ok */
uint32_t dsp_dma_alloc(uint32_t size, uint64_t *pa);	/* zeroed, mapped; IOVA, 0 on failure */
int dsp_smmu_check(void);				/* reports a fault; 1 if there was one */
void dsp_smmu_shutdown(void);				/* streams fault, memory freed */

#endif
