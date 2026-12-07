#pragma once
#include <stdint.h>
void probe_usb(void);
/* RPMh helpers (usbprobe.c), shared with gpuprobe.c */
uint32_t cmddb_find(uint32_t name);	/* up to 4 chars, little-endian */
void rpmh_vote_bcm(uint32_t a0, uint32_t a1, uint32_t a2);	/* active-only, x=y=1 */
void rpmh_write_bcm(const uint32_t addr[3], const uint32_t data[3]);	/* active-only, raw data */
