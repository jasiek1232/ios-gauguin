/* CS35L41 speaker amp bring-up without its DSP (cs35l41.c). */
#ifndef CS35L41_H
#define CS35L41_H
#include <stdbool.h>
#include <stdint.h>

/* register access over I2C (audiod.c): 0 = ok */
int cs_rd(unsigned addr, uint32_t reg, uint32_t *v);
int cs_wr(unsigned addr, uint32_t reg, uint32_t v);

/*
 * After a reset: check the part, apply errata and OTP trims, the board's boost and ASP setup
 * (TDM DSP-A slave, 32-bit slots, 16-bit words at 48 kHz, PLL from a 12.288 MHz SCLK), the PCM
 * path straight from ASPRX1 (slot 1 if right), the analog gain (0..20) and digital volume (dB).
 */
int cs_amp_setup(unsigned addr, bool right, int gain, int vol_db);
int cs_amp_on(unsigned addr);		/* with SCLK running: amp on, GLOBAL_EN */
uint32_t cs_amp_errors(unsigned addr);	/* IRQ1_STATUS1 error bits (short, overtemp, boost) */
void cs_amp_off(unsigned addr);		/* GLOBAL_EN off, wait for PDN_DONE, amp off */

#endif
