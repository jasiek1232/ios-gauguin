#pragma once
#include <stdint.h>
/* Scan [lo, hi) (already mapped cacheable) for the previous kernel's console text. */
void probe_log(uint64_t lo, uint64_t hi);
