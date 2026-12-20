/*
 * CS35L41 bring-up for gauguin's speaker amp, without the amp's own DSP (no Cirrus protection
 * firmware): the PCM goes straight from the ASP to the DAC, and the volume is capped low.
 *
 * Sequence and values from Xiaomi's driver in their audio-kernel (MiCode/vendor_qcom_opensource_
 * audio-kernel 91b2cd73, asoc/codecs/cs35l41: cs35l41_probe, cs35l41_otp_unpack, cs35l41_set_pdata,
 * cs35l41_component_probe, cs35l41_set_dai_fmt, cs35l41_pcm_hw_params, cs35l41_component_set_sysclk,
 * cs35l41_main_amp_event, the DAPM path ASPRX1 -> PCM Source "ASP" -> CLASS H -> Main AMP, and the
 * tables in cs35l41-tables.c), with the phone's DT (cirrus,boost-peak-milliamp 4000, boost-ind
 * 1000 nH, boost-cap 15 uF, temp-warn 3, asp-sdout-hiz 1, right-channel-amp on 0x40) and the
 * vendor mixer defaults (ASPRX1 slot 1 for the speaker, 0 for the earpiece). gauguin's parts read
 * DEVID 0x35a41 (CS35L41LV), REVID 0xb2, OTPID 1.
 */
#include <stdio.h>
#include <unistd.h>
#include "cs35l41.h"

#define DEVID			0x00000000u
#define REVID			0x00000004u
#define OTPID			0x00000010u
#define TEST_KEY		0x00000040u
#define OTP_MEM0		0x00000400u
#define PWR_CTRL1		0x00002014u
#define PWR_CTRL2		0x00002018u
#define PWR_CTRL3		0x0000201cu
#define DEVID_OTP		0x00002850u
#define PLL_CLK_CTRL		0x00002c04u
#define GLOBAL_CLK_CTRL		0x00002c0cu
#define BST_VCTRL2		0x00003804u
#define BST_PEAK_CUR		0x00003808u
#define BST_COEFF		0x00003810u
#define BST_SLOPE_LBST		0x00003814u
#define BST_DCM_CTRL		0x0000381cu
#define VIMON_SPKMON_RESYNC	0x00004100u
#define DTEMP_WARN_THLD		0x00004220u
#define VPVBST_FS_SEL		0x00004400u
#define SP_ENABLES		0x00004800u
#define SP_FORMAT		0x00004808u
#define SP_HIZ_CTRL		0x0000480cu
#define SP_FRAME_RX_SLOT	0x00004820u
#define SP_RX_WL		0x00004840u
#define DAC_PCM1_SRC		0x00004c00u
#define AMP_DIG_VOL_CTRL	0x00006000u
#define AMP_GAIN_CTRL		0x00006c04u
#define IRQ1_STATUS1		0x00010010u
#define IRQ1_STATUS3		0x00010018u
#define IRQ1_STATUS4		0x0001001cu
#define IRQ1_MASK1		0x00010110u
#define DSP1_CCM_CORE_CTRL	0x02bc1000u
#define DSP1_XM_ACCEL_PL0_PRI	0x02bc2020u
#define DSP1_YM_ACCEL_PL0_PRI	0x02bc20e0u

#define CHIP_ID			0x35a40u
#define CHIP_ID_LV		0x35a41u
#define REVID_B2		0xb2u
#define OTP_BOOT_DONE		0x02u		/* IRQ1_STATUS4 */
#define OTP_BOOT_ERR		0x80000000u	/* IRQ1_STATUS3 */
#define PDN_DONE		0x00800000u	/* IRQ1_STATUS1 */
#define ERRORS			(0x80000000u | 0x00020000u | 0x00008000u | 0x0100u | 0x80u | 0x40u)
					/* AMP_SHORT, TEMP_ERR, TEMP_WARN, BST_SHORT, BST_DCM_UVP, BST_OVP */
#define PCM_SRC_ASPRX1		0x08u
#define REFCLK_12288000		0x33u	/* cs35l41_pll_sysclk */
#define FS_48K			0x03u
#define MIN_VOL_DB		-102

static unsigned nerr;

static uint32_t rd(unsigned a, uint32_t reg)
{
	uint32_t v = 0;
	if (cs_rd(a, reg, &v))
		nerr++;
	return v;
}

static void wr(unsigned a, uint32_t reg, uint32_t v)
{
	if (cs_wr(a, reg, v))
		nerr++;
}

static void upd(unsigned a, uint32_t reg, uint32_t mask, uint32_t v)
{
	wr(a, reg, (rd(a, reg) & ~mask) | (v & mask));
}

static uint32_t genmask(unsigned h, unsigned l)
{
	return (0xffffffffu >> (31 - h)) & (0xffffffffu << l);
}

/* cs35l41-tables.c otp_map_1, the map for DEVID_OTP 0x35a41 OTPID 1 (and 0x35a40 OTPIDs 1, 8) */
static const struct { uint32_t reg; uint8_t shift, size; } otp_map_1[] = {
	{ 0x00002030, 0, 4 },	/* TRIM_OSC_FREQ_TRIM */
	{ 0x00002030, 7, 1 },	/* TRIM_OSC_TRIM_DONE */
	{ 0x0000208c, 24, 6 },	/* TST_DIGREG_VREF_TRIM */
	{ 0x00002090, 14, 4 },	/* TST_REF_TRIM */
	{ 0x00002090, 10, 4 },	/* TST_REF_TEMPCO_TRIM */
	{ 0x0000300c, 11, 4 },	/* PLL_LDOA_TST_VREF_TRIM */
	{ 0x0000394c, 23, 2 },	/* BST_ATEST_CM_VOFF */
	{ 0x00003950, 0, 7 },	/* BST_ATRIM_IADC_OFFSET */
	{ 0x00003950, 8, 7 },	/* BST_ATRIM_IADC_GAIN1 */
	{ 0x00003950, 16, 8 },	/* BST_ATRIM_IPKCOMP_OFFSET1 */
	{ 0x00003950, 24, 8 },	/* BST_ATRIM_IPKCOMP_GAIN1 */
	{ 0x00003954, 0, 7 },	/* BST_ATRIM_IADC_OFFSET2 */
	{ 0x00017040, 16, 8 },	/* WAFER_ID */
	{ 0x00017040, 24, 8 },	/* DVS */
	{ 0x00017044, 0, 24 },	/* LOT_NUMBER */
};

static int otp_unpack(unsigned a)
{
	uint32_t id = rd(a, OTPID), devid = rd(a, DEVID_OTP);
	unsigned word, bit = 16;
	if (devid == CHIP_ID_LV && id == 1)
		word = 4;
	else if (devid == CHIP_ID && (id == 1 || id == 8))
		word = 2;
	else {
		printf("amp 0x%02x: no OTP map for DEVID_OTP %#x OTPID %#x\n", a, devid, id);
		return -1;
	}
	uint32_t otp[32];
	for (unsigned i = 0; i < 32; i++)
		otp[i] = rd(a, OTP_MEM0 + 4 * i);
	wr(a, TEST_KEY, 0x55);
	wr(a, TEST_KEY, 0xaa);
	for (unsigned i = 0; i < sizeof(otp_map_1) / sizeof(otp_map_1[0]); i++) {
		unsigned size = otp_map_1[i].size;
		uint32_t v;
		if (bit + size - 1 >= 32) {
			v = (otp[word] & genmask(31, bit)) >> bit;
			word++;
			v |= (otp[word] & genmask(bit + size - 33, 0)) << (32 - bit);
			bit += size - 32;
		} else {
			v = (otp[word] & genmask(bit + size - 1, bit)) >> bit;
			bit += size;
		}
		if (bit == 32) {
			bit = 0;
			word++;
		}
		unsigned sh = otp_map_1[i].shift;
		upd(a, otp_map_1[i].reg, genmask(sh + size - 1, sh), v << sh);
	}
	wr(a, TEST_KEY, 0xcc);
	wr(a, TEST_KEY, 0x33);
	printf("amp 0x%02x: OTP trims applied (DEVID_OTP %#x OTPID %u, map 1 from word %s)\n", a, devid, id,
	       devid == CHIP_ID_LV ? "4" : "2");
	return 0;
}

int cs_amp_setup(unsigned a, bool right, int gain, int vol_db)
{
	nerr = 0;
	uint32_t s4 = 0;
	for (unsigned i = 0; i < 100 && !(s4 & OTP_BOOT_DONE); i++) {
		usleep(1000);
		s4 = rd(a, IRQ1_STATUS4);
	}
	if (!(s4 & OTP_BOOT_DONE) || (rd(a, IRQ1_STATUS3) & OTP_BOOT_ERR)) {
		printf("amp 0x%02x: OTP boot %s (status4 %#x)\n", a, s4 & OTP_BOOT_DONE ? "error" : "not done", s4);
		return -1;
	}
	uint32_t devid = rd(a, DEVID), rev = rd(a, REVID);
	if ((devid != CHIP_ID && devid != CHIP_ID_LV) || rev != REVID_B2 || nerr) {
		printf("amp 0x%02x: DEVID %#x REVID %#x (%u I2C errors): not the B2 part this is written for\n", a, devid,
		       rev, nerr);
		return -1;
	}
	wr(a, IRQ1_MASK1, 0x7ffcfe3fu);	/* INT1_MASK_DEFAULT */
	/* cs35l41_revb2_errata_patch */
	wr(a, TEST_KEY, 0x5555);
	wr(a, TEST_KEY, 0xaaaa);
	wr(a, VIMON_SPKMON_RESYNC, 0);
	wr(a, 0x00004310, 0);
	wr(a, VPVBST_FS_SEL, 0);
	wr(a, BST_DCM_CTRL, 0x51);
	wr(a, DSP1_YM_ACCEL_PL0_PRI, 0);
	wr(a, DSP1_XM_ACCEL_PL0_PRI, 0);
	wr(a, TEST_KEY, 0xcccc);
	wr(a, TEST_KEY, 0x3333);
	if (otp_unpack(a))
		return -1;
	wr(a, DSP1_CCM_CORE_CTRL, 0);
	/* set_pdata: boost for 1.0 uH (LBST 0), 15 uF (range 0): K1 0x24, K2 0x24, slope 0x75; 4000 mA peak */
	upd(a, BST_COEFF, 0xff, 0x24);
	upd(a, BST_COEFF, 0xff00, 0x24u << 8);
	upd(a, BST_SLOPE_LBST, 0xff00, 0x75u << 8);
	upd(a, BST_SLOPE_LBST, 0x3, 0);
	upd(a, BST_PEAK_CUR, 0x7f, (4000 - 1600) / 50 + 0x10);
	upd(a, DTEMP_WARN_THLD, 0x3, 3);
	upd(a, SP_HIZ_CTRL, 0x3, 1);
	upd(a, PLL_CLK_CTRL, 1u << 16, 1u << 16);	/* PLL_FORCE_EN */
	wr(a, BST_VCTRL2, 0x5);	/* component_probe: BST_CTL_LIM_EN, class H tracking */
	/* set_dai_fmt(CBS_CFS | DSP_A), normal clocks: ASP format 0, SCLK/LRCLK slave, not inverted */
	upd(a, SP_FORMAT, 0x0700 | 0x10 | 0x01 | 0x04 | 0x40, 0);
	/* hw_params: 48 kHz; SCLK = 8 slots x 32 bits x 48 kHz = 12.288 MHz; RX slots 32 bits, words 16 */
	upd(a, GLOBAL_CLK_CTRL, 0x1f, FS_48K);
	upd(a, PLL_CLK_CTRL, 0x0800, 0x0800);		/* open loop */
	upd(a, PLL_CLK_CTRL, 0x07e0, REFCLK_12288000 << 5);
	upd(a, PLL_CLK_CTRL, 0x10, 0);			/* PLL_CLK_EN off */
	upd(a, PLL_CLK_CTRL, 0x07, 0);			/* source SCLK */
	upd(a, PLL_CLK_CTRL, 0x0800, 0);
	upd(a, PLL_CLK_CTRL, 0x10, 0x10);
	upd(a, PLL_CLK_CTRL, 1u << 16, 1u << 16);
	upd(a, SP_FORMAT, 0xff000000u, 32u << 24);
	upd(a, SP_RX_WL, 0x3f, 16);
	/* mixer: ASPRX1 slot, PCM source ASPRX1, gains */
	upd(a, SP_FRAME_RX_SLOT, 0x3f, right ? 1 : 0);
	upd(a, DAC_PCM1_SRC, 0x7f, PCM_SRC_ASPRX1);
	if (gain < 0)
		gain = 0;
	if (gain > 20)
		gain = 20;
	upd(a, AMP_GAIN_CTRL, 0x1fu << 5, (uint32_t)gain << 5);
	if (vol_db < MIN_VOL_DB)
		vol_db = MIN_VOL_DB;
	if (vol_db > 0)
		vol_db = 0;
	upd(a, AMP_DIG_VOL_CTRL, 0x7ffu << 3, ((uint32_t)(vol_db * 8) & 0x7ffu) << 3);
	printf("amp 0x%02x: set up (DEVID %#x): TDM DSP-A slave, slot %u, 16-bit/32 at 48 kHz, PLL from 12.288 MHz "
	       "SCLK, PCM from ASPRX1, gain %d, volume %d dB; SP_FORMAT %#x PLL %#x GAIN %#x VOL %#x PWR2 %#x, %u I2C "
	       "errors\n",
	       a, devid, right ? 1 : 0, gain, vol_db, rd(a, SP_FORMAT), rd(a, PLL_CLK_CTRL), rd(a, AMP_GAIN_CTRL),
	       rd(a, AMP_DIG_VOL_CTRL), rd(a, PWR_CTRL2), nerr);
	return nerr ? -1 : 0;
}

int cs_amp_on(unsigned a)
{
	nerr = 0;
	wr(a, IRQ1_STATUS1, 0xffffffffu);		/* clear stale status */
	upd(a, SP_ENABLES, 1u << 16, 1u << 16);		/* ASPRX1 */
	upd(a, PWR_CTRL3, 1u << 4, 1u << 4);		/* CLASS H */
	upd(a, PWR_CTRL2, 1u, 1u);			/* Main AMP */
	/* cs35l41_pup_patch, then GLOBAL_EN */
	wr(a, TEST_KEY, 0x55);
	wr(a, TEST_KEY, 0xaa);
	wr(a, 0x00002084, 0x002f1aa0);
	wr(a, TEST_KEY, 0xcc);
	wr(a, TEST_KEY, 0x33);
	upd(a, PWR_CTRL1, 1u, 1u);
	usleep(1000);
	uint32_t s1 = rd(a, IRQ1_STATUS1);
	printf("amp 0x%02x: on (PWR_CTRL1 %#x PWR_CTRL2 %#x PWR_CTRL3 %#x, IRQ1_STATUS1 %#x), %u I2C errors\n", a,
	       rd(a, PWR_CTRL1), rd(a, PWR_CTRL2), rd(a, PWR_CTRL3), s1, nerr);
	return nerr || (s1 & ERRORS) ? -1 : 0;
}

uint32_t cs_amp_errors(unsigned a)
{
	uint32_t v = 0;
	if (cs_rd(a, IRQ1_STATUS1, &v))
		return 0xffffffffu;	/* lost the amp: treat as an error */
	return v & ERRORS;
}

void cs_amp_off(unsigned a)
{
	nerr = 0;
	upd(a, PLL_CLK_CTRL, 1u << 16, 0);
	upd(a, PWR_CTRL1, 1u, 0);
	uint32_t s1 = 0;
	for (unsigned i = 0; i < 100 && !(s1 & PDN_DONE); i++) {
		s1 = rd(a, IRQ1_STATUS1);
		if (!(s1 & PDN_DONE))
			usleep(1000);
	}
	wr(a, IRQ1_STATUS1, PDN_DONE);
	/* cs35l41_pdn_patch */
	wr(a, TEST_KEY, 0x55);
	wr(a, TEST_KEY, 0xaa);
	wr(a, 0x00002084, 0x002f1aa3);
	wr(a, TEST_KEY, 0xcc);
	wr(a, TEST_KEY, 0x33);
	upd(a, PWR_CTRL2, 1u, 0);
	upd(a, SP_ENABLES, 1u << 16, 0);
	printf("amp 0x%02x: off (%s, IRQ1_STATUS1 %#x), %u I2C errors\n", a, s1 & PDN_DONE ? "PDN_DONE" : "no PDN_DONE",
	       s1, nerr);
}
