#pragma once
#include <stdint.h>

#include "device.h"

struct mmu_info {
	uint64_t img_lo, img_hi, ttbr;
	uint64_t sctlr_before, sctlr_after;
	int n_l3;
};

int mmu_enable(struct mmu_info *info);
uint64_t mmu_probe(uintptr_t va);
int mmu_map_ram(uint64_t lo, uint64_t hi);
/* Discard cached copies of [start, end): memory written by MMU-off cores. */
void dcache_inval_range(uintptr_t start, uintptr_t end);
