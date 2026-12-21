/*
 * audiod: gauguin (Mi 10T Lite, SM7225 "lagoon") sound bring-up from userland,
 * over /dev/pmem (xnu bsd/dev/sweet_pmem.c), like wland does for the modem.
 *
 *   audiod gpio        state of the amps' reset line (GPIO 47)
 *   audiod amp         release the amps' reset and read both CS35L41 IDs over I2C
 *   audiod adsp        boot the audio DSP (TrustZone PAS 1) and wait for its "ready"
 *   audiod state       the DSP's SMP2P state
 *   audiod stop        shut the DSP down (asks it first when it is healthy)
 *   audiod run [SECS]  (re)boot the DSP, then QRTR (pd-mapper, TFTP) and APR on its GLINK edge;
 *                      log for SECS (default 120), and the crash reason if it fails
 *   audiod serve       as run, until killed: play what the SweetHaptics plug-in's "Speaker" device
 *                      writes to /var/tmp/sweetaudio.pcm through the speaker amp (AUDIOD_SPK, default
 *                      -5 dB, capped at -5 dB); the port and amp run only while samples come
 *   audiod reason      the DSP's crash reason (SMEM item 423, the DT's qcom,smem-id)
 *   audiod apr         GLINK to the DSP, its APR channel, the audio core's state and service versions
 *   AUDIOD_TONE=SECS audiod run ...: also play a 1 kHz tone at -20 dBFS into the speaker port (TERT TDM),
 *                      amps untouched, TDM pins not muxed: the DSP plays into its own port (q6.c)
 *   AUDIOD_SPK=DB      with AUDIOD_TONE: mux the TERT TDM pins and drive the speaker amp (0x40, no DSP)
 *                      at digital volume DB (capped at -5 dB), analog gain at its lowest
 *   AUDIOD_NOHEAP=1    create the audio PD without its 3 MiB remote heap (nothing hyp-assigned)
 *   AUDIOD_KEEP=1      leave the DSP running at exit (its remote heap then stays with it)
 *
 * Hardware, from the phone's own device tree (port/dt/live.dts):
 *   - speaker amp cs35l41@40, earpiece amp cs35l41@41 ("RCV") on qupv3_se7_i2c,
 *     i2c@984000 = QUP wrapper 1 SE1, pins gpio27/28 function qup11 (1), both
 *     amps reset by gpio47 (active low)
 *   - qcom,lpass@3000000: pil-tz-generic, pas-id 1, firmware "adsp", memory
 *     pil_adsp_mem 0x88d00000 + 0x2800000, proxy votes lcx.lvl / lmx.lvl
 *     (vdd_lpi_cx/mx 384 = TURBO), signal-aop, SMP2P qcom,smem = <443 429>
 *     (in, out), remote pid 2, IPCC <3 2> (LPASS client, SMP2P signal)
 * Clocks: Xiaomi gauguin-r-oss drivers/clk/qcom/gcc-lagoon.c (wrap1 S1 RCG
 * 0x22148, branch 0x22144, vote 0x52000 bit 21). Pin functions:
 * drivers/pinctrl/qcom/pinctrl-lagoon.c. GENI I2C as xnu 0118 (gauguin_haptic.c).
 * CS35L41: 32-bit big-endian register addresses and values; DEVID (0x0) reads
 * 0x35a40 (Linux sound/soc/codecs/cs35l41.h).
 *
 * Only AUDIOD_SPK enables an amp's output (cs35l41.c); otherwise GLOBAL_EN stays 0 and, out of
 * reset, the CS35L41 sits in standby. gauguin's amps are the CS35L41LV (DEVID 0x35a41), REVID B2.
 */
#include <stdbool.h>
#ifdef __APPLE__
#include <pthread.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "pmem.h"
#include "smem.h"
#include "adsp_link.h"
#include "qrtr_adsp.h"
#include "dsp_smmu.h"
#include "fastrpc.h"
#include "q6.h"
#include "cs35l41.h"
#include <signal.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <errno.h>
#include <fcntl.h>

/* ---- GPIO (TLMM), GCC, GENI I2C on wrapper 1 SE1 ---- */

#define TLMM		0x0f100000ull
#define GCC		0x00100000ull
#define GCC_VOTE	0x52000u	/* wrap1: core2x 16, core 17, m_ahb 18, s_ahb 19, s1 21 */
#define S1_RCG		0x22148u
#define S1_CBCR		0x22144u
#define SE		0x00984000ull
#define GPIO_SDA	27u
#define GPIO_SCL	28u
#define GPIO_AMP_RST	47u

#define SE_STATUS	0x040u
#define SE_MCLK		0x048u
#define SE_IF_DIS	0x064u
#define SE_FW		0x068u
#define SE_CLK_SEL	0x07cu
#define SE_DMA		0x258u
#define I2C_TX_LEN	0x26cu
#define I2C_RX_LEN	0x270u
#define I2C_SCL_CNT	0x278u
#define SE_CMD		0x600u
#define SE_CTRL		0x604u
#define SE_IRQ		0x610u
#define SE_IRQ_EN	0x614u
#define SE_IRQ_CLR	0x618u
#define SE_TXF		0x700u
#define SE_RXF		0x780u
#define SE_RXF_ST	0x804u
#define SE_TX_WM	0x80cu
#define SE_HW0		0xe24u
#define SE_ERRS		((1u << 1) | (1u << 2) | (1u << 3) | (1u << 10) | (1u << 12) | (1u << 13))
#define PACK0		0x0007f8feu
#define PACK1		0x000ffefeu
#define I2C_WRITE	1u
#define I2C_READ	2u
#define STOP_STRETCH	(1u << 2)

static unsigned se_depth;
static uint32_t last_irq;

static bool wait_clear(uint64_t pa, uint32_t mask)
{
	for (unsigned i = 0; i < 20000; i++) {
		if (!(rd32(pa) & mask))
			return true;
	}
	return false;
}

static void gpio_show(unsigned n, const char *what)
{
	uint32_t cfg = rd32(TLMM + 0x1000ull * n), io = rd32(TLMM + 0x1000ull * n + 4);
	printf("gpio%u (%s): func %u pull %u drive %u mA %s, in %u out %u\n", n, what, (cfg >> 2) & 0xf, cfg & 3,
	       ((cfg >> 6) & 7) * 2 + 2, cfg & 0x200 ? "output" : "input", io & 1, (io >> 1) & 1);
}

/* function, drive (mA), pull (0 none, 1 down, 3 up), output enable + level */
static void gpio_set(unsigned n, unsigned func, unsigned drv_ma, unsigned pull, bool out, bool high)
{
	uint64_t c = TLMM + 0x1000ull * n;
	if (out)
		wr32(c + 4, (rd32(c + 4) & ~2u) | (high ? 2u : 0u));
	wr32(c, (rd32(c) & ~0x3ffu) | pull | (func << 2) | ((drv_ma / 2 - 1) << 6) | (out ? 0x200u : 0u));
}

static int clocks(void)
{
	uint64_t rcg = GCC + S1_RCG;
	wr32(GCC + GCC_VOTE, rd32(GCC + GCC_VOTE) | (0xfu << 16) | (1u << 21));
	if (rd32(rcg + 0x14) & 1u) {
		/* DFS: performance level 0 must be XO/1 = 19.2 MHz */
		if ((rd32(rcg + 0x1c) & 0x71fu) != 1u) {
			fprintf(stderr, "i2c: S1 DFS level 0 = %#x, not XO/1\n", rd32(rcg + 0x1c));
			return -1;
		}
	} else {
		wr32(rcg + 4, (rd32(rcg + 4) & ~0x371fu) | 1u);
		wr32(rcg, rd32(rcg) | 1u);
		if (!wait_clear(rcg, 1u)) {
			fprintf(stderr, "i2c: S1 RCG update timeout\n");
			return -1;
		}
	}
	static const uint32_t br[] = { 0x22004, 0x22008, 0x2200c, 0x22010, S1_CBCR };
	for (unsigned i = 0; i < sizeof(br) / sizeof(br[0]); i++) {
		if (!(rd32(GCC + br[i]) & 2u) && !wait_clear(GCC + br[i], 1u << 31)) {
			fprintf(stderr, "i2c: GCC branch %#x halted (%#x)\n", br[i], rd32(GCC + br[i]));
			return -1;
		}
	}
	return 0;
}

static int se_init(void)
{
	uint32_t fw = rd32(SE + SE_FW), hw0 = rd32(SE + SE_HW0);
	se_depth = (hw0 >> 16) & 0x3fu;
	printf("i2c: se fw %#x if_dis %#x hw0 %#x status %#x\n", fw, rd32(SE + SE_IF_DIS), hw0, rd32(SE + SE_STATUS));
	if (((fw >> 8) & 0xffu) != 3u || (rd32(SE + SE_IF_DIS) & 1u) || ((hw0 >> 24) & 0x3fu) != 32u || se_depth < 2u) {
		fprintf(stderr, "i2c: the SE is not I2C with a usable 32-bit FIFO\n");
		return -1;
	}
	if (rd32(SE + SE_STATUS) & 1u) {
		wr32(SE + SE_CTRL, 2);
		usleep(1000);
	}
	wr32(SE + 0xe18, 0);
	wr32(SE + 0xe1c, 0);
	wr32(SE + 0x644, 0);
	wr32(SE + SE_IRQ_CLR, 0xffffffffu);
	wr32(SE + 0x648, 0xffffffffu);
	wr32(SE + SE_DMA, 0);
	wr32(SE + 0x28, rd32(SE + 0x28) | 0x7fu);
	wr32(SE + 0xe30, rd32(SE + 0xe30) | 0x0fu);
	wr32(SE + 0x24, 0x7f);
	wr32(SE + 0x20, 1);
	/* 400 kHz from 19.2 MHz: clk_div 2, t_high 5, t_low 12, t_cycle 24 */
	wr32(SE + SE_CLK_SEL, 0);
	wr32(SE + SE_MCLK, (2u << 4) | 1u);
	wr32(SE + I2C_SCL_CNT, (5u << 20) | (12u << 10) | 24u);
	wr32(SE + 0x254, 0);
	wr32(SE + 0x260, PACK0);
	wr32(SE + 0x264, PACK1);
	wr32(SE + 0x284, PACK0);
	wr32(SE + 0x288, PACK1);
	wr32(SE + SE_TX_WM, 0);
	wr32(SE + 0x810, 0);
	wr32(SE + 0x814, se_depth - 2);
	wr32(SE + SE_IRQ_EN, 0xffffffffu);
	return 0;
}

/* One I2C message to addr: write n (<= 8) bytes or read n (<= 4) bytes. 0, or -1 (no ack: -2). */
static int i2c_msg(unsigned addr, bool rd, uint8_t *b, unsigned n, bool stretch)
{
	if (!wait_clear(SE + SE_STATUS, 1u))
		return -1;
	wr32(SE + SE_IRQ_CLR, 0xffffffffu);
	wr32(SE + (rd ? I2C_RX_LEN : I2C_TX_LEN), n);
	wr32(SE + SE_CMD, ((rd ? I2C_READ : I2C_WRITE) << 27) | (addr << 9) | (stretch ? STOP_STRETCH : 0u));
	if (!rd) {
		for (unsigned o = 0; o < n; o += 4) {
			uint32_t w = 0;
			for (unsigned j = o; j < n && j < o + 4; j++)
				w |= (uint32_t)b[j] << (8 * (j - o));
			wr32(SE + SE_TXF, w);
		}
	}
	unsigned got = 0;
	for (unsigned spin = 0; spin < 20000u; spin++) {
		if (rd) {
			unsigned c = rd32(SE + SE_RXF_ST) & 0x1ffffffu;
			while (c--) {
				uint32_t w = rd32(SE + SE_RXF);
				for (unsigned j = 0; j < 4 && got < n; j++)
					b[got++] = (uint8_t)(w >> (8 * j));
			}
		}
		uint32_t irq = last_irq = rd32(SE + SE_IRQ);
		if (irq & SE_ERRS)
			break;
		if ((irq & 1u) && (!rd || got == n)) {
			wr32(SE + SE_IRQ_CLR, irq);
			return 0;
		}
	}
	wr32(SE + SE_CTRL, 2);	/* abort */
	usleep(1000);
	wr32(SE + SE_IRQ_CLR, 0xffffffffu);
	return (last_irq & (1u << 10)) ? -2 : -1;
}

/* CS35L41 register read: 32-bit address, then 32-bit value, both big-endian. */
int cs_rd(unsigned addr, uint32_t reg, uint32_t *v)
{
	uint8_t a[4] = { (uint8_t)(reg >> 24), (uint8_t)(reg >> 16), (uint8_t)(reg >> 8), (uint8_t)reg }, d[4];
	int e = i2c_msg(addr, false, a, 4, true);
	if (!e)
		e = i2c_msg(addr, true, d, 4, false);
	if (!e)
		*v = (uint32_t)d[0] << 24 | (uint32_t)d[1] << 16 | (uint32_t)d[2] << 8 | d[3];
	return e;
}

/* CS35L41 register write: address and value in one 8-byte message */
int cs_wr(unsigned addr, uint32_t reg, uint32_t v)
{
	uint8_t b[8] = { (uint8_t)(reg >> 24), (uint8_t)(reg >> 16), (uint8_t)(reg >> 8), (uint8_t)reg,
			 (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
	return i2c_msg(addr, false, b, 8, false);
}

static int cmd_amp(void)
{
	gpio_show(GPIO_AMP_RST, "amp reset, before");
	if (clocks() || se_init())
		return 1;
	gpio_set(GPIO_SDA, 1, 2, 3, false, false);	/* qup11, pull-up */
	gpio_set(GPIO_SCL, 1, 2, 3, false, false);
	if (!(rd32(TLMM + 0x1000ull * GPIO_AMP_RST + 4) & 1)) {
		/* in reset: release it (CS35L41 needs >= 1 ms after reset before I2C) */
		gpio_set(GPIO_AMP_RST, 0, 2, 0, true, true);
		usleep(5000);
		printf("amp: reset released\n");
	}
	gpio_show(GPIO_AMP_RST, "amp reset, now");
	static const struct { unsigned addr; const char *name; } amps[] = { { 0x40, "speaker" }, { 0x41, "earpiece" } };
	static const struct { uint32_t reg; const char *name; } regs[] = {
		{ 0x0000, "DEVID" }, { 0x0004, "REVID" }, { 0x0010, "OTPID" }, { 0x2014, "PWR_CTRL1 (GLOBAL_EN)" },
	};
	int bad = 0;
	for (unsigned a = 0; a < 2; a++) {
		for (unsigned r = 0; r < sizeof(regs) / sizeof(regs[0]); r++) {
			uint32_t v = 0;
			int e = cs_rd(amps[a].addr, regs[r].reg, &v);
			if (e) {
				printf("amp %s (0x%02x): %s -> %s (irq %#x)\n", amps[a].name, amps[a].addr, regs[r].name,
				       e == -2 ? "no ack" : "error", last_irq);
				bad++;
				break;
			}
			printf("amp %s (0x%02x): %s = 0x%08x%s\n", amps[a].name, amps[a].addr, regs[r].name, v,
			       r == 0 ? (v == 0x35a40 ? " (CS35L41)" : v == 0x35a41 ? " (CS35L41LV)" : " (not a CS35L41?)") : "");
		}
	}
	return bad ? 1 : 0;
}

/*
 * ---- the speaker: TERT TDM pins and the CS35L41 at 0x40, around q6_tone (AUDIOD_SPK) ----
 * Pins from the DT's tert_tdm_pinctl (qcom,msm-cdc-pinctrl), functions from pinctrl-lagoon.c:
 * gpio72 SCLK, gpio74 WS (mi2s_2 = 1, 8 mA, no pull, output-high), gpio73 data out (mi2s_2 = 1),
 * gpio60 data in (mi2s_2 = 3); asleep: GPIO, 2 mA, pull-down, input. The amp is the right channel
 * (cirrus,right-channel-amp): slot 1. No speaker protection: digital volume capped at SPK_MAX_DB
 * and the analog gain at its lowest. -5 dB is the user's pick (2026-12-21): -30 and -20 dB were
 * too quiet for a ringtone. With no thermal or excursion protection, long loud playback can still
 * hurt the speaker.
 */
#define SPK_ADDR	0x40u
#define SPK_MAX_DB	(-5)
#define SPK_GAIN	0
static int spk_db = -40;

static void tdm_pins(bool on)
{
	static const struct { unsigned gpio, func; bool out; } p[] = { { 72, 1, true }, { 74, 1, true }, { 73, 1, false },
								  { 60, 3, false } };
	for (unsigned i = 0; i < 4; i++) {
		if (on)
			gpio_set(p[i].gpio, p[i].func, 8, 0, p[i].out, true);
		else
			gpio_set(p[i].gpio, 0, 2, 1, false, false);
	}
	printf("spk: TERT TDM pins %s\n", on ? "muxed (mi2s_2)" : "back to GPIO inputs, pulled down");
}

static int spk_prepare(void)
{
	if (clocks() || se_init())
		return -1;
	gpio_set(GPIO_SDA, 1, 2, 3, false, false);
	gpio_set(GPIO_SCL, 1, 2, 3, false, false);
	/* a fresh reset (both amps share gpio47): >= 2 ms low, then 2 ms before I2C (cs35l41_probe) */
	gpio_set(GPIO_AMP_RST, 0, 2, 0, true, false);
	usleep(3000);
	gpio_set(GPIO_AMP_RST, 0, 2, 0, true, true);
	usleep(3000);
	tdm_pins(true);
	return cs_amp_setup(SPK_ADDR, true, SPK_GAIN, spk_db);
}

static int spk_start(void)
{
	return cs_amp_on(SPK_ADDR);
}

static int spk_check(void)
{
	uint32_t e = cs_amp_errors(SPK_ADDR);
	if (e)
		printf("spk: IRQ1_STATUS1 error bits %#x\n", e);
	return e != 0;
}

static void spk_stop(void)
{
	cs_amp_off(SPK_ADDR);
}

static void spk_release(void)
{
	tdm_pins(false);
	/* back as found: amps held in reset (gpio47 an input pulled down) */
	gpio_set(GPIO_AMP_RST, 0, 2, 1, false, false);
	gpio_show(GPIO_AMP_RST, "amp reset, after");
}

static const struct q6_amp spk = { spk_prepare, spk_start, spk_check, spk_stop, spk_release };

/* ---- cmd-db, RPMh votes, IPCC, AOSS QMP (as wland) ---- */

static int cmddb_aux(const char *id, uint64_t *aux, uint32_t *len)
{
	uint64_t db = rd32(0x0c3f000cull);
	if (rd32(db + 4) != 0x0c0330db)
		return -1;
	uint64_t data = db + 4 + 4 + 8 * 16 + 4 + 4;
	for (uint32_t r = 0; r < 8; r++) {
		uint64_t rh = db + 8 + 16 * r;
		uint32_t w0 = rd32(rh), w1 = rd32(rh + 4);
		uint32_t hoff = w0 >> 16, doff = w1 & 0xffff, cnt = w1 >> 16;
		for (uint32_t e = 0; e < cnt; e++) {
			uint64_t ent = data + hoff + 24 * e;
			char name[9];
			for (uint32_t i = 0; i < 8; i++)
				name[i] = (char)(rd32(ent + (i & ~3u)) >> (8 * (i & 3)));
			name[8] = 0;
			if (strncmp(name, id, 8))
				continue;
			uint32_t w5 = rd32(ent + 20);
			*len = w5 & 0xffff;
			*aux = data + doff + (w5 >> 16);
			return 0;
		}
	}
	return -1;
}

static uint32_t aux16(uint64_t aux, uint32_t i)
{
	return (rd32(aux + 2 * (i & ~1u)) >> (16 * (i & 1))) & 0xffff;
}

/* Vote ARC resource res at the lowest level index whose corner is >= want (else the top one). */
static int vote_corner(const char *res, unsigned want)
{
	uint64_t aux;
	uint32_t len, idx = 0, top = 0;
	int found = 0;
	if (cmddb_aux(res, &aux, &len)) {
		fprintf(stderr, "%s: not in cmd-db\n", res);
		return -1;
	}
	printf("%s:", res);
	for (uint32_t i = 0; i < len / 2; i++) {
		uint32_t c = aux16(aux, i);
		printf(" [%u]=%u", i, c);
		if (c)
			top = i;
		if (!found && c >= want) {
			idx = i;
			found = 1;
		}
	}
	printf("\n");
	if (!found)
		idx = top;
	uint32_t off[1] = { 0 }, val[1] = { idx };
	int rc;
	for (int t = 0; t < 50; t++) {
		rc = pm_rpmh(res, 1, off, val);
		if (rc != 16)	/* EBUSY: another RPMh user, try again */
			break;
		usleep(2000);
	}
	printf("vote %s level index %u (corner %u, want %u) -> %d\n", res, idx, aux16(aux, idx), want, rc);
	return rc;
}

#define IPCC		0x00408000ull
#define IPCC_SEND_ID	0x0c
#define IPCC_AOP	0u
#define IPCC_LPASS	3u
#define IPCC_SIG_SMP2P	2u

static void ipcc_send(unsigned client, unsigned signal)
{
	wr32(IPCC + IPCC_SEND_ID, (client << 16) | signal);
}

#define QMP_RAM		0x0c300000ull
#define QMP_UP		0x0000ffffu

/* waits go by the clock: run from SSH, iOS coalesces a background process's sleeps */
static int wait_eq(uint64_t pa, uint32_t want, int ms)
{
	uint64_t end = adsp_link_ms() + (uint64_t)ms;
	do {
		if (rd32(pa) == want)
			return 0;
		usleep(1000);
	} while (adsp_link_ms() < end);
	return -1;
}

static int qmp_open(void)
{
	if (rd32(QMP_RAM) != 0x4d41494c || rd32(QMP_RAM + 4) != 1) {
		fprintf(stderr, "qmp: magic %08x version %u\n", rd32(QMP_RAM), rd32(QMP_RAM + 4));
		return -1;
	}
	if (rd32(QMP_RAM + 0x24) == QMP_UP && rd32(QMP_RAM + 0x2c) == QMP_UP && rd32(QMP_RAM + 0x30) == QMP_UP)
		return 0;	/* already open (wland opens it at boot) */
	wr32(QMP_RAM + 0x10, rd32(QMP_RAM + 0x0c));
	wr32(QMP_RAM + 0x24, QMP_UP);
	ipcc_send(IPCC_AOP, 0);
	if (wait_eq(QMP_RAM + 0x28, QMP_UP, 1000))
		return -1;
	wr32(QMP_RAM + 0x2c, QMP_UP);
	ipcc_send(IPCC_AOP, 0);
	if (wait_eq(QMP_RAM + 0x14, QMP_UP, 1000))
		return -1;
	wr32(QMP_RAM + 0x18, QMP_UP);
	ipcc_send(IPCC_AOP, 0);
	return wait_eq(QMP_RAM + 0x30, QMP_UP, 1000);
}

static int qmp_send(const char *msg)
{
	if (qmp_open())
		return -1;
	uint32_t off = rd32(QMP_RAM + 0x38), buf[16] = { 0 };
	/* the mailbox is shared with wland: wait until it is empty */
	if (wait_eq(QMP_RAM + off, 0, 1000))
		return -1;
	strncpy((char *)buf, msg, sizeof(buf) - 1);
	for (int i = 0; i < 16; i++)
		wr32(QMP_RAM + off + 4 + 4 * i, buf[i]);
	wr32(QMP_RAM + off, sizeof(buf));
	(void)rd32(QMP_RAM + off);
	ipcc_send(IPCC_AOP, 0);
	int rc = wait_eq(QMP_RAM + off, 0, 1000);
	printf("qmp: \"%s\" -> %s\n", msg, rc ? "TIMEOUT" : "acked");
	return rc;
}

/* ---- SMP2P with the ADSP (Linux qcom_smp2p), SMEM host 2 ---- */

#define SMEM_HOST_ADSP	2u
#define SMP2P_IN	443u
#define SMP2P_OUT	429u
#define SMP2P_MAGIC	0x504d5324u	/* "$SMP" */

static void wr_name(uint64_t pa, const char *name)
{
	char n[16] = { 0 };
	strncpy(n, name, sizeof(n));
	for (int i = 0; i < 16; i += 4) {
		uint32_t w;
		memcpy(&w, n + i, 4);
		wr32(pa + i, w);
	}
}

static int smp2p_create(void)
{
	uint64_t pa;
	if (smem_alloc(SMEM_HOST_ADSP, SMP2P_OUT, 20 + 16 * 20, &pa)) {
		fprintf(stderr, "smp2p: cannot allocate item %u\n", SMP2P_OUT);
		return -1;
	}
	if (rd32(pa) != SMP2P_MAGIC) {
		wr32(pa + 8, 0 | (2u << 16));		/* local pid 0, remote pid 2 */
		wr32(pa + 12, 16 | (1u << 16));		/* 16 entries, 1 valid */
		wr32(pa + 16, 0);
		wr_name(pa + 20, "master-kernel");
		wr32(pa + 36, 0);
		wr32(pa + 0, SMP2P_MAGIC);
		__asm__ volatile("dsb sy" ::: "memory");
		wr32(pa + 4, 1 | (1u << 8));		/* version 1, features: SSR ack */
	}
	printf("smp2p: outbound item %u at %llx\n", SMP2P_OUT, (unsigned long long)pa);
	ipcc_send(IPCC_LPASS, IPCC_SIG_SMP2P);
	return 0;
}

/* address of the value of entry name in item (0 = found) */
static int smp2p_entry(unsigned item, const char *name, uint64_t *va)
{
	uint64_t pa;
	uint32_t sz;
	if (smem_get(SMEM_HOST_ADSP, item, &pa, &sz) || rd32(pa) != SMP2P_MAGIC)
		return -1;
	uint32_t n = rd32(pa + 12) >> 16;
	for (uint32_t i = 0; i < n && i < 16; i++) {
		uint64_t e = pa + 20 + 20ull * i;
		char nm[17];
		for (int k = 0; k < 16; k++)
			nm[k] = (char)(rd32(e + (k & ~3)) >> (8 * (k & 3)));
		nm[16] = 0;
		if (!strcmp(nm, name)) {
			*va = e + 16;
			return 0;
		}
	}
	return -1;
}

static int smp2p_in_value(const char *name, uint32_t *v)
{
	uint64_t va;
	if (smp2p_entry(SMP2P_IN, name, &va))
		return -1;
	*v = rd32(va);
	return 0;
}

/*
 * SSR handshake (Linux qcom_smp2p_do_ssr_ack): after a restart the DSP flips
 * RESTART_DONE (its flags bit 0) and waits for the same in our RESTART_ACK
 * (bit 1). Also reports changes of its state bits (slave-kernel: 0 err-fatal,
 * 1 ready, 2 handover, 3 stop-ack).
 */
static uint32_t dsp_state = 0xffffffffu;
static void smp2p_service(void)
{
	uint64_t ip, op;
	uint32_t sz, v;
	if (smem_get(SMEM_HOST_ADSP, SMP2P_IN, &ip, &sz) == 0 && rd32(ip) == SMP2P_MAGIC &&
	    smem_get(SMEM_HOST_ADSP, SMP2P_OUT, &op, &sz) == 0) {
		uint32_t want = (rd32(ip + 16) & 1) ? 2 : 0;
		if ((rd32(op + 16) & 2) != want) {
			wr32(op + 16, (rd32(op + 16) & ~2u) | want);
			ipcc_send(IPCC_LPASS, IPCC_SIG_SMP2P);
			printf("smp2p: restart %s\n", want ? "acked" : "ack cleared");
		}
	}
	if (smp2p_in_value("slave-kernel", &v) == 0 && v != dsp_state) {
		printf("[%6llu] smp2p: DSP state %x%s%s%s%s\n", (unsigned long long)adsp_link_ms(), v, v & 1 ? " ERR-FATAL" : "",
		       v & 2 ? " ready" : "", v & 4 ? " handover" : "", v & 8 ? " stop-ack" : "");
		dsp_state = v;
	}
}

static void smp2p_show(void)
{
	static const unsigned items[] = { SMP2P_IN, SMP2P_OUT };
	for (unsigned k = 0; k < 2; k++) {
		uint64_t pa;
		uint32_t sz;
		if (smem_get(SMEM_HOST_ADSP, items[k], &pa, &sz)) {
			printf("smp2p item %u: absent\n", items[k]);
			continue;
		}
		uint32_t w1 = rd32(pa + 4), pids = rd32(pa + 8), counts = rd32(pa + 12);
		printf("smp2p item %u at %llx: magic %08x ver %u feat %x pids %u->%u entries %u/%u flags %x\n", items[k],
		       (unsigned long long)pa, rd32(pa), w1 & 0xff, w1 >> 8, pids & 0xffff, pids >> 16, counts >> 16,
		       counts & 0xffff, rd32(pa + 16));
		for (uint32_t i = 0; i < (counts >> 16) && i < 16; i++) {
			uint64_t e = pa + 20 + 20ull * i;
			char name[17];
			for (int c = 0; c < 16; c++)
				name[c] = (char)(rd32(e + (c & ~3)) >> (8 * (c & 3)));
			name[16] = 0;
			printf("  entry %u: %-16s value %08x\n", i, name, rd32(e + 16));
		}
	}
}

/* ---- ADSP boot: TrustZone PAS (Linux qcom_q6v5_pas + qcom_mdt_loader) ---- */

#define PAS_ADSP	1
#define ADSP_PA		0x88d00000ull
#define ADSP_SIZE	0x02800000ull
#define FW_DIR		"/var/local/fw/modem"
#define SCM_PIL(cmd)	(0x42000000ull | (2u << 8) | (cmd))
#define MDT_TYPE(f)	(((f) >> 24) & 7u)
#define MDT_HASH	2u
#define MDT_RELOC	(1u << 27)

struct phdr { uint32_t type, offset, vaddr, paddr, filesz, memsz, flags, align; };

static int64_t scm(uint32_t cmd, uint64_t arginfo, uint64_t a, uint64_t b, uint64_t c, uint64_t *r1)
{
	uint64_t x[8] = { SCM_PIL(cmd), arginfo, a, b, c, 0, 0, 0 };
	pm_smc(x);
	if (r1)
		*r1 = x[1];
	return (int64_t)x[0];
}

static uint8_t *slurp(const char *path, size_t *len)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return NULL;
	fseek(f, 0, SEEK_END);
	*len = (size_t)ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t *b = malloc(*len + 1);
	if (b && fread(b, 1, *len, f) != *len) {
		free(b);
		b = NULL;
	}
	fclose(f);
	return b;
}

static bool loadable(const struct phdr *p)
{
	return p->type == 1 && MDT_TYPE(p->flags) != MDT_HASH && p->memsz;
}

static int cmd_adsp(void)
{
	uint32_t v;
	if (smp2p_in_value("slave-kernel", &v) == 0 && (v & 2) && !(v & 9)) {
		printf("adsp: already running (state %x)\n", v);
		return 0;
	}

	/* 1. proxy votes (vdd_lpi_cx / vdd_lpi_mx at 384 = TURBO) */
	if (vote_corner("lcx.lvl", 384) || vote_corner("lmx.lvl", 384))
		return 1;
	if (smp2p_create())
		return 1;

	/* 2. metadata: ELF header + program headers + hash segment */
	size_t mlen;
	uint8_t *mdt = slurp(FW_DIR "/adsp.mdt", &mlen);
	if (!mdt) {
		fprintf(stderr, "adsp: no %s/adsp.mdt\n", FW_DIR);
		return 1;
	}
	uint32_t phoff = 0, phnum = 0;
	memcpy(&phoff, mdt + 0x1c, 4);
	memcpy(&phnum, mdt + 0x2c, 2);
	if (mlen < 0x34 || phoff + 32ull * phnum > mlen) {
		fprintf(stderr, "adsp: bad mdt\n");
		return 1;
	}
	struct phdr *ph = (struct phdr *)(mdt + phoff);
	int hash = -1;
	bool reloc = false;
	uint64_t lo = UINT64_MAX, hi = 0;
	for (uint32_t i = 0; i < phnum; i++) {
		if (MDT_TYPE(ph[i].flags) == MDT_HASH)
			hash = (int)i;
		if (!loadable(&ph[i]))
			continue;
		if (ph[i].flags & MDT_RELOC)
			reloc = true;
		if (ph[i].paddr < lo)
			lo = ph[i].paddr;
		if (ph[i].paddr + (uint64_t)ph[i].memsz > hi)
			hi = ph[i].paddr + (uint64_t)ph[i].memsz;
	}
	if (hash < 0 || lo == UINT64_MAX) {
		fprintf(stderr, "adsp: no hash segment or nothing to load\n");
		return 1;
	}
	uint64_t span = (hi - lo + 0xfff) & ~0xfffull, base = reloc ? ADSP_PA : lo;
	printf("adsp: %u segments, image %llx-%llx%s -> %llx\n", phnum, (unsigned long long)lo, (unsigned long long)hi,
	       reloc ? " (relocatable)" : "", (unsigned long long)base);
	if (base < ADSP_PA || base + span > ADSP_PA + ADSP_SIZE) {
		fprintf(stderr, "adsp: image does not fit pil_adsp_mem %llx+%llx\n", ADSP_PA, ADSP_SIZE);
		return 1;
	}
	size_t ehsz = phoff + 32ull * phnum, meta_len = ehsz + ph[hash].filesz;
	uint8_t *meta = malloc(meta_len);
	memcpy(meta, mdt, ehsz);
	if (ph[hash].offset + ph[hash].filesz <= mlen) {
		memcpy(meta + ehsz, mdt + ph[hash].offset, ph[hash].filesz);
	} else {
		char path[128];
		size_t hl;
		snprintf(path, sizeof(path), FW_DIR "/adsp.b%02d", hash);
		uint8_t *h = slurp(path, &hl);
		if (!h || hl < ph[hash].filesz) {
			fprintf(stderr, "adsp: hash segment %s missing\n", path);
			return 1;
		}
		memcpy(meta + ehsz, h, ph[hash].filesz);
		free(h);
	}
	uint64_t meta_pa = pm_alloc(meta_len, 0x1000);
	if (!meta_pa)
		return 1;
	pm_wr(meta_pa, meta, meta_len);
	uint64_t r1 = 0;
	int64_t rc = scm(1, 2 | (2u << 6), PAS_ADSP, meta_pa, 0, &r1);
	printf("adsp: init image (%zu bytes metadata at %llx) -> %lld/%llx\n", meta_len, (unsigned long long)meta_pa,
	       (long long)rc, (unsigned long long)r1);
	if (rc || r1)
		return 1;

	/* 3. memory setup (relocatable images), then the segments */
	if (reloc) {
		rc = scm(2, 3, PAS_ADSP, base, span, &r1);
		printf("adsp: mem setup %llx+%llx -> %lld/%llx\n", (unsigned long long)base, (unsigned long long)span,
		       (long long)rc, (unsigned long long)r1);
		if (rc || r1)
			return 1;
	}
	uint64_t total = 0;
	static uint8_t zeros[0x10000];
	for (uint32_t i = 0; i < phnum; i++) {
		if (!loadable(&ph[i]))
			continue;
		uint64_t pa = base + (ph[i].paddr - lo);
		if (ph[i].filesz) {
			char path[128];
			size_t sl;
			snprintf(path, sizeof(path), FW_DIR "/adsp.b%02u", i);
			uint8_t *seg = slurp(path, &sl);
			if (!seg || sl < ph[i].filesz) {
				fprintf(stderr, "adsp: %s missing or short\n", path);
				return 1;
			}
			pm_wr(pa, seg, (ph[i].filesz + 3) & ~3u);
			free(seg);
			total += ph[i].filesz;
		}
		for (uint64_t o = (ph[i].filesz + 3) & ~3ull; o < ph[i].memsz; o += sizeof(zeros)) {
			uint64_t n = ph[i].memsz - o < sizeof(zeros) ? ph[i].memsz - o : sizeof(zeros);
			pm_wr(pa + o, zeros, (n + 3) & ~3ull);
		}
	}
	printf("adsp: %llu bytes of segments loaded\n", (unsigned long long)total);

	/* 4. tell the AOP, then authenticate and release reset; the last run's state bits stay until the DSP
	 * rewrites them: forget them */
	uint64_t ve;
	if (smp2p_entry(SMP2P_IN, "slave-kernel", &ve) == 0)
		wr32(ve, 0);
	dsp_state = 0xffffffffu;
	qmp_send("{class: image, res: load_state, name: adsp, val: on}");
	rc = scm(5, 1, PAS_ADSP, 0, 0, &r1);
	printf("adsp: auth and reset -> %lld/%llx\n", (long long)rc, (unsigned long long)r1);
	pm_free(meta_pa);	/* TrustZone keeps using the metadata until authentication */
	if (rc || r1)
		return 1;

	/* 5. wait for SMP2P "ready" (bit 1) */
	uint64_t start = adsp_link_ms();
	while (adsp_link_ms() < start + 30000) {
		smp2p_service();
		if (smp2p_in_value("slave-kernel", &v) == 0 && (v & 2) && !(v & 1)) {
			printf("adsp: ready after %llu ms (state %x)\n", (unsigned long long)(adsp_link_ms() - start), v);
			smp2p_show();
			return 0;
		}
		usleep(20000);
	}
	printf("adsp: no ready in 30 s\n");
	smp2p_show();
	return 1;
}

static int cmd_apr(void)
{
	uint32_t v;
	if (smp2p_in_value("slave-kernel", &v) || !(v & 2)) {
		fprintf(stderr, "apr: the DSP is not running (run audiod adsp)\n");
		return 1;
	}
	if (adsp_link_init())
		return 1;
	q6_start(NULL);
	for (int t = 0; t < 1000 && !q6_open(); t++)
		adsp_link_poll(10);
	adsp_link_poll(200);	/* the other channels' opens, and intents */
	adsp_link_list();
	if (!q6_open()) {
		printf("apr: channel %s not open in 10 s\n", APR_CHAN);
		return 1;
	}
	if (!q6_core_ready(25)) {
		printf("apr: audio core not ready\n");
		return 1;
	}
	q6_versions();
	return 0;
}

static void print_reason(void)
{
	uint64_t pa;
	uint32_t sz;
	if (smem_get(SMEM_HOST_GLOBAL, 423, &pa, &sz) && smem_get(SMEM_HOST_ADSP, 423, &pa, &sz)) {
		printf("reason: no SMEM item 423\n");
		return;
	}
	char r[512] = { 0 };
	uint32_t n = sz < sizeof(r) - 1 ? sz : sizeof(r) - 1;
	for (uint32_t i = 0; i < n; i += 4) {
		uint32_t w = rd32(pa + i);
		memcpy(r + i, &w, i + 4 <= n ? 4 : n - i);
	}
	for (uint32_t i = 0; i < n; i++)
		if (r[i] && (r[i] < 32 || r[i] > 126))
			r[i] = '.';
	printf("reason (%u bytes at %llx): \"%s\"\n", sz, (unsigned long long)pa, r);
}

/* Linux qcom_q6v5_pas adsp_stop: stop request over SMP2P (unless it crashed), PAS shutdown, AOP load_state off */
static int cmd_stop(void)
{
	uint32_t v = 0;
	uint64_t mk;
	smp2p_in_value("slave-kernel", &v);
	printf("stop: DSP state %x\n", v);
	if ((v & 2) && !(v & 1) && smp2p_entry(SMP2P_OUT, "master-kernel", &mk) == 0) {
		wr32(mk, rd32(mk) | 1u);
		ipcc_send(IPCC_LPASS, IPCC_SIG_SMP2P);
		uint64_t end = adsp_link_ms() + 5000;
		int acked = 0;
		while (!acked && adsp_link_ms() < end) {
			acked = smp2p_in_value("slave-kernel", &v) == 0 && (v & 8);
			if (!acked)
				usleep(20000);
		}
		printf("stop: %s (state %x)\n", acked ? "stop-ack" : "no stop-ack in 5 s", v);
	}
	uint64_t r1 = 0;
	int64_t rc = scm(6, 1, PAS_ADSP, 0, 0, &r1);
	printf("stop: PAS shutdown -> %lld/%llx\n", (long long)rc, (unsigned long long)r1);
	if (smp2p_entry(SMP2P_OUT, "master-kernel", &mk) == 0)
		wr32(mk, rd32(mk) & ~1u);
	qmp_send("{class: image, res: load_state, name: adsp, val: off}");
	return rc || r1 ? 1 : 0;
}

static void on_signal(int sig)
{
	printf("run: signal %d\n", sig);
	exit(1);	/* atexit: q6_teardown, then dsp_smmu_shutdown */
}

/*
 * The sensors PD reads /sys/devices/soc0/{hw_platform, platform_subtype, platform_subtype_id,
 * platform_version, soc_id, revision} (its sns_reg_config) to pick its registry. Write them under
 * the fastrpc root as the stock kernel's socinfo shows them (Xiaomi drivers/soc/qcom/socinfo.c:
 * SMEM item 137; hw_platform at +52, platform_version +56, subtype +64; platform 35 = "GAUGUIN").
 */
static void write_socinfo(void)
{
	uint64_t pa;
	uint32_t sz;
	if (smem_get(SMEM_HOST_GLOBAL, 137, &pa, &sz) || sz < 68) {
		printf("socinfo: no SMEM item 137\n");
		return;
	}
	uint32_t fmt = rd32(pa), id = rd32(pa + 4), ver = rd32(pa + 8), plat = rd32(pa + 52), pver = rd32(pa + 56),
		 sub = rd32(pa + 64);
	static const struct { uint32_t id; const char *name; } plats[] = {
		{ 0, "Unknown" }, { 1, "Surf" }, { 2, "FFA" }, { 3, "Fluid" }, { 4, "SVLTE_FFA" }, { 5, "SLVTE_SURF" },
		{ 7, "MDM_MTP_NO_DISPLAY" }, { 8, "MTP" }, { 9, "Liquid" }, { 10, "Dragon" }, { 11, "QRD" }, { 13, "HRD" },
		{ 14, "DTV" }, { 21, "RCM" }, { 23, "STP" }, { 24, "SBC" }, { 31, "HDK" }, { 34, "IDP" }, { 35, "GAUGUIN" },
	};
	static const char *qrd_sub[] = { "QRD", "SKUAA", "SKUF", "SKUAB", "SKUG", "INVALID" };
	static const char *sub_names[] = { "Unknown", "charm", "strange", "strange_2a", "Invalid" };
	const char *pname = NULL;
	for (unsigned i = 0; i < sizeof(plats) / sizeof(plats[0]); i++)
		if (plats[i].id == plat)
			pname = plats[i].name;
	const char *sname = plat == 11 ? qrd_sub[sub < 5 ? sub : 5] : sub_names[sub < 4 ? sub : 4];
	char v[6][40];
	snprintf(v[0], 40, "%.32s\n", pname ? pname : "Unknown");
	snprintf(v[1], 40, "%.32s\n", sname);
	snprintf(v[2], 40, "%u\n", sub);
	snprintf(v[3], 40, "%u\n", pver);
	snprintf(v[4], 40, "%d\n", (int)id);
	snprintf(v[5], 40, "%u.%u\n", ver >> 16, ver & 0xffff);
	static const char *files[] = { "hw_platform", "platform_subtype", "platform_subtype_id", "platform_version",
				       "soc_id", "revision" };
	mkdir("/var/local/fw/adsp-fs/sys", 0755);
	mkdir("/var/local/fw/adsp-fs/sys/devices", 0755);
	mkdir("/var/local/fw/adsp-fs/sys/devices/soc0", 0755);
	for (int i = 0; i < 6; i++) {
		char path[128];
		snprintf(path, sizeof(path), "/var/local/fw/adsp-fs/sys/devices/soc0/%s", files[i]);
		FILE *f = fopen(path, "w");
		if (f) {
			fputs(v[i], f);
			fclose(f);
		}
	}
	printf("socinfo: format %#x id %u version %#x platform %u (%s) version %u subtype %u (%s)\n", fmt, id, ver, plat,
	       pname ? pname : "?", pver, sub, sname);
}

/* stock DT: fastrpc compute banks 10-12 for the ADSP, and the audio ion stream (buffers for ASM) */
static const uint16_t dsp_sids[] = { 0x1003, 0x1004, 0x1005, 0x1001 };

/*
 * The audio PD's remote heap, as msm adsprpc gives it at INIT_CREATE_STATIC: 3 MiB (quic/fastrpc's
 * memlen) below 4 GiB (the DT's adsp_mem alloc-ranges) hyp-assigned from HLOS to the DT's
 * qcom,adsp-remoteheap-vmid <0x16 0x25>, read/write/exec each (secure_buffer.c hyp_assign_phys:
 * SIP call MP 0xc/0x16, the layout wland's scm.c uses for rmtfs). XNU runs in the high bank, so a
 * pm_alloc buffer is above 4 GiB: the heap is fixed low RAM XNU leaves alone, in the free gap
 * between rmtfs (0xc9001000 +0x280000) and the GPU (0xd0000000). It is accessed only through
 * pmem's device mapping (zeroed before the assign: no cached lines to write back later).
 * Given back to HLOS after the DSP has stopped. RHEAP_FILE says it is still the DSP's (this boot):
 * a crashed run left it assigned, and assigning it again would fail (or, as rmtfs saw, hang).
 */
#define VMID_HLOS	3u
#define PERM_RWX	7u
#define SCM_MEM_ASSIGN	0x42000c16ull
#define RHEAP_PA	0xcc000000ull
#define RHEAP_SIZE	(3u << 20)
#define RHEAP_FILE	"/var/local/audiod-rheap"
static const uint32_t rheap_vm[2] = { 0x16, 0x25 };
static int rheap_state;	/* 0 HLOS's, 2 the DSP's */
static int dsp_stopped;

static int64_t hyp_assign(uint64_t pa, uint64_t size, const uint32_t *src, unsigned nsrc,
			  const uint32_t *dst, unsigned ndst)
{
	struct { uint64_t addr, size; } info = { pa, size };
	struct { uint32_t vm, perm; uint64_t ctx; uint32_t ctx_size, pad; } d[2];
	uint64_t b = pm_alloc(4096, 4096);
	if (!b || ndst > 2)
		return -1000;
	memset(d, 0, sizeof(d));
	for (unsigned i = 0; i < ndst; i++) {
		d[i].vm = dst[i];
		d[i].perm = PERM_RWX;
	}
	/* args 3..9 go in a buffer at x5 (scm.c allocate_extra_arg_buffer) */
	uint64_t ext[7] = { 4ull * nsrc, b + 128, sizeof(d[0]) * ndst, 0, 0, 0, 0 };
	pm_wr(b, &info, sizeof(info));
	pm_wr(b + 64, src, 4 * nsrc);
	pm_wr(b + 128, d, sizeof(d[0]) * ndst);
	pm_wr(b + 512, ext, sizeof(ext));
	/* SCM_ARGS(7, RO, VAL, RO, VAL, RO, VAL, VAL) */
	uint64_t x[8] = { SCM_MEM_ASSIGN, 7 | 1u << 4 | 1u << 8 | 1u << 12, b, sizeof(info), b + 64, b + 512, 0, 0 };
	pm_smc(x);
	pm_free(b);
	return (int64_t)x[0];
}

static long long boot_time(void)
{
	struct timeval bt = { 0, 0 };
	size_t l = sizeof(bt);
	sysctlbyname("kern.boottime", &bt, &l, NULL, 0);
	return (long long)bt.tv_sec;
}

static uint64_t rheap_get(void)
{
	if (getenv("AUDIOD_NOHEAP"))
		return 0;
	long long fb = 0;
	unsigned long long fpa = 0;
	FILE *f = fopen(RHEAP_FILE, "r");
	if (f) {
		if (fscanf(f, "%lld %llx", &fb, &fpa) != 2)
			fb = 0;
		fclose(f);
	}
	if (fb == boot_time() && fpa == RHEAP_PA) {
		printf("rheap: %u KiB at %#llx still the DSP's from an earlier run\n", RHEAP_SIZE >> 10, fpa);
		rheap_state = 2;
		return RHEAP_PA;
	}
	static const uint32_t zero[1024];
	for (uint32_t o = 0; o < RHEAP_SIZE; o += sizeof(zero))
		pm_wr(RHEAP_PA + o, zero, sizeof(zero));
	/* written first: if the call goes through and we die, the next run must not assign it again */
	f = fopen(RHEAP_FILE, "w");
	if (!f) {
		printf("rheap: %s: %s\n", RHEAP_FILE, strerror(errno));
		return 0;
	}
	fprintf(f, "%lld %llx\n", boot_time(), RHEAP_PA);
	fclose(f);
	uint32_t hlos = VMID_HLOS;
	int64_t rc = hyp_assign(RHEAP_PA, RHEAP_SIZE, &hlos, 1, rheap_vm, 2);
	printf("rheap: %u KiB at %#llx assigned to VMs 0x16, 0x25 -> %lld\n", RHEAP_SIZE >> 10, RHEAP_PA,
	       (long long)rc);
	if (rc) {
		unlink(RHEAP_FILE);
		return 0;
	}
	rheap_state = 2;
	return RHEAP_PA;
}

static void rheap_put(void)
{
	if (rheap_state != 2)
		return;
	if (!dsp_stopped) {
		printf("rheap: left with the DSP (%s)\n", RHEAP_FILE);
		return;
	}
	uint32_t hlos = VMID_HLOS;
	int64_t rc = hyp_assign(RHEAP_PA, RHEAP_SIZE, rheap_vm, 2, &hlos, 1);
	printf("rheap: given back to HLOS -> %lld\n", (long long)rc);
	if (!rc)
		unlink(RHEAP_FILE);
	rheap_state = 0;
}

/*
 * At exit the DSP goes down too (unless AUDIOD_KEEP): left running, its PDs have no listener and its
 * streams fault, and one left with the audio PD took the whole phone down minutes later.
 */
static void stop_at_exit(void)
{
	if (getenv("AUDIOD_KEEP"))
		return;
	printf("run: stopping the DSP (no one serves it after we exit)\n");
	dsp_stopped = cmd_stop() == 0;
}

/* while we wait for the DSP: its links, SSR, the sensors PD's file server, SMMU faults */
static void run_idle(void);

/*
 * ---- serve: iOS's speaker samples from the SweetHaptics plug-in (mediaserverd) ----
 * The plug-in writes interleaved stereo S16 at 48 kHz into the FIFO SERVE_FIFO in writes of at most
 * PIPE_BUF bytes (so each is whole or refused). Here they go into a ring, mixed to mono for the one
 * speaker; a play session (q6_play: AFE port, stream, amp) runs while samples keep coming and stops
 * after SERVE_IDLE_MS without any. The FIFO is read only while the ring holds less than SERVE_HIGH
 * frames: a blocking writer (cat FILE > FIFO) is paced by the DSP, and the plug-in's non-blocking
 * writes are refused while audiod is behind. That bounds the latency (ring plus pipe buffer).
 */
#define SERVE_FIFO	"/var/tmp/sweetaudio.pcm"
#define SERVE_RING	24000u		/* frames: 500 ms */
#define SERVE_HIGH	4800u		/* 100 ms */
#define SERVE_IDLE_MS	2000u
static int serve_fd = -1;
static int16_t serve_ring[SERVE_RING];
static unsigned serve_head, serve_tail;	/* frames, free-running */
static uint8_t serve_part[4];
static unsigned serve_npart;
static uint64_t serve_last_ms;
static unsigned long serve_in, serve_dropped, serve_sessions;

static int serve_open(void)
{
	struct stat sb;
	if (lstat(SERVE_FIFO, &sb) == 0 && !S_ISFIFO(sb.st_mode)) {
		printf("serve: %s exists and is not a FIFO\n", SERVE_FIFO);
		return -1;
	}
	if (lstat(SERVE_FIFO, &sb) != 0 && mkfifo(SERVE_FIFO, 0666)) {
		printf("serve: mkfifo %s: %s\n", SERVE_FIFO, strerror(errno));
		return -1;
	}
	chmod(SERVE_FIFO, 0666);	/* mediaserverd runs as mobile */
	serve_fd = open(SERVE_FIFO, O_RDONLY | O_NONBLOCK);
	if (serve_fd < 0) {
		printf("serve: open %s: %s\n", SERVE_FIFO, strerror(errno));
		return -1;
	}
	printf("serve: reading %s (stereo S16, 48 kHz)\n", SERVE_FIFO);
	return 0;
}

/* read what the FIFO has into the ring; 1 when anything came */
static int serve_pump(void)
{
	uint8_t b[4096];
	int got = 0;
	for (;;) {
		unsigned level = serve_head - serve_tail;
		if (level >= SERVE_HIGH)
			break;
		size_t want = (size_t)(SERVE_HIGH - level) * 4 - serve_npart;
		ssize_t n = read(serve_fd, b, want < sizeof b ? want : sizeof b);
		if (n <= 0)
			break;
		got = 1;
		for (ssize_t i = 0; i < n; i++) {
			serve_part[serve_npart++] = b[i];
			if (serve_npart < 4)
				continue;
			serve_npart = 0;
			int16_t l = (int16_t)(serve_part[0] | serve_part[1] << 8), r = (int16_t)(serve_part[2] | serve_part[3] << 8);
			serve_in++;
			if (serve_head - serve_tail >= SERVE_RING) {
				serve_dropped++;
				continue;
			}
			serve_ring[serve_head++ % SERVE_RING] = (int16_t)(((int)l + (int)r) / 2);
		}
	}
	if (got)
		serve_last_ms = adsp_link_ms();
	return got;
}

static unsigned serve_fill(int16_t *pcm, unsigned frames)
{
	serve_pump();
	unsigned level = serve_head - serve_tail;
	unsigned n = level < frames ? level : frames;
	for (unsigned i = 0; i < frames; i++) {
		int16_t v = i < n ? serve_ring[serve_tail++ % SERVE_RING] : 0;
		pcm[2 * i] = pcm[2 * i + 1] = v;
	}
	return n;
}

static int serve_more(void)
{
	serve_pump();
	return adsp_link_ms() - serve_last_ms < SERVE_IDLE_MS;
}

static const struct q6_src serve_src = { serve_fill, serve_more };

/* between sessions: start one once samples arrive */
static void serve_poll(void)
{
	if (serve_fd < 0 || !serve_pump())
		return;
	serve_sessions++;
	unsigned long in0 = serve_in, dr0 = serve_dropped;
	printf("[%6llu] serve: samples arrive: session %lu\n", (unsigned long long)adsp_link_ms(), serve_sessions);
	int rc = q6_play(0, &serve_src);
	printf("[%6llu] serve: session %lu %s: %lu frames in, %lu dropped\n", (unsigned long long)adsp_link_ms(),
	       serve_sessions, rc ? "FAILED" : "ended (idle)", serve_in - in0, serve_dropped - dr0);
	serve_head = serve_tail = 0;
	serve_npart = 0;
	if (rc) {
		/* don't spin on a broken path: drain and wait a little */
		uint64_t e = adsp_link_ms() + 1000;
		while (adsp_link_ms() < e)
			run_idle();
		while (serve_pump())
			serve_head = serve_tail = 0;
		serve_head = serve_tail = 0;
	}
}

static void run_idle(void)
{
	adsp_link_poll(5);
	smp2p_service();
	frpc_poll();
	dsp_smmu_check();
}

static int cmd_run(unsigned secs, bool serve)
{
	uint32_t v = 0;
	int want_root = getenv("AUDIOD_ROOTPD") != NULL, sns = 0, root = 0, aud = 0, toned = 0, sreg = 0;
	unsigned tone = getenv("AUDIOD_TONE") ? (unsigned)atoi(getenv("AUDIOD_TONE")) : 0;
	if (serve)
		tone = 0;
	if ((tone || serve) && (getenv("AUDIOD_SPK") || serve)) {
		spk_db = getenv("AUDIOD_SPK") ? atoi(getenv("AUDIOD_SPK")) : SPK_MAX_DB;
		if (spk_db > SPK_MAX_DB)
			spk_db = SPK_MAX_DB;
		printf("run: %s goes to the speaker amp, digital volume %d dB (cap %d), gain %d\n",
		       serve ? "iOS's output" : "the tone", spk_db,
		       SPK_MAX_DB, SPK_GAIN);
		q6_set_amp(&spk);
	}
	smp2p_in_value("slave-kernel", &v);
	if (v & 1) {
		printf("run: the DSP crashed earlier:\n");
		print_reason();
		if (cmd_stop())
			return 1;
		v = 0;
	}
	write_socinfo();
	/* the DSP's fastrpc streams get their page-table bank before it boots */
	if (dsp_smmu_init(dsp_sids, 4))
		return 1;
	atexit(dsp_smmu_shutdown);	/* runs last: the streams fault, then the memory goes */
	atexit(rheap_put);	/* after the DSP has stopped */
	atexit(stop_at_exit);
	atexit(q6_teardown);	/* runs first */
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	signal(SIGHUP, on_signal);
	/* running = ready, no err-fatal, no stop-ack (after audiod stop the ready bit stays set) */
	if (!((v & 2) && !(v & 9)) && cmd_adsp())
		return 1;
	if (adsp_link_init())
		return 1;
	qrtr_adsp_start();
	q6_start(run_idle);
	if (frpc_start())
		return 1;
	int core = 0, listed = 0, afe = 0;
	if (serve && serve_open())
		return 1;
	uint64_t end = adsp_link_ms() + secs * 1000ull;
	while (serve || adsp_link_ms() < end) {
		adsp_link_poll(5);
		smp2p_service();
		frpc_poll();
		dsp_smmu_check();
		if (!sns && frpc_channel_open())
			sns = frpc_attach("sensors", 2) ? -1 : 1;
		/* the PDs' states from the DSP's service registry, as Linux's audio notifier listens */
		if (!sreg && qrtr_servreg_ready()) {
			qrtr_servreg_listen("msm/adsp/root_pd");
			qrtr_servreg_listen("msm/adsp/sensor_pd");
			qrtr_servreg_listen("msm/adsp/audio_pd");
			sreg = 1;
		}
		/* the audio PD (AFE, ADM, ASM live there) is created from our side, as audioadsprpcd does */
		if (!aud && sns && (sreg || adsp_link_ms() > 5000) && frpc_channel_open()) {
			uint64_t h = rheap_get();
			aud = frpc_create_static("audiopd", 1, h, h ? RHEAP_SIZE : 0) ? -1 : 1;
		}
		if (want_root && !root && sns && frpc_channel_open())
			root = frpc_attach("root", 0) ? -1 : 1;
		if (dsp_state != 0xffffffffu && (dsp_state & 1)) {
			printf("[%6llu] run: the DSP crashed\n", (unsigned long long)adsp_link_ms());
			print_reason();
			adsp_link_list();
			return 1;
		}
		if (!listed && adsp_link_ms() > 3000) {
			adsp_link_list();
			listed = 1;
		}
		if (!core && q6_open()) {
			core = q6_core_ready(20) ? 1 : -1;
			if (core > 0)
				q6_versions();
		}
		/* a tone once the core is up and the audio PD exists (q6_tone waits for its AFE) */
		if (tone && !toned && core > 0 && aud > 0 && adsp_link_ms() > 3000) {
			toned = q6_tone(tone, 1000, -20) ? -1 : 1;
		}
		/* serve: once the audio PD's AFE answers (q6_play waits for it), play what the plug-in sends */
		if (serve && core > 0 && aud > 0 && adsp_link_ms() > 3000) {
			if (!afe) {
				afe = 1;
				printf("[%6llu] serve: ready\n", (unsigned long long)adsp_link_ms());
			}
			serve_poll();
		}
	}
	adsp_link_list();
	printf("[%6llu] run: DSP alive after %u s (state %x), QRTR %s, audio core %s, sensors PD %s, audio PD %s, "
	       "%u reverse calls\n",
	       (unsigned long long)adsp_link_ms(), secs, dsp_state, qrtr_adsp_up() ? "up" : "silent",
	       core > 0 ? "ready" : core < 0 ? "NOT ready" : "not asked", sns > 0 ? "attached" : sns < 0 ? "NOT attached" : "-",
	       aud > 0 ? "created" : aud < 0 ? "NOT created" : "-", frpc_calls());
	if (tone)
		printf("run: tone %s\n", toned > 0 ? "played" : toned < 0 ? "FAILED" : "not tried");
	return 0;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
#ifdef __APPLE__
	/* not a background task: otherwise iOS stretches every short sleep (polling the DSP) */
	pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
	(void)adsp_link_ms();
	if (argc < 2) {
		fprintf(stderr, "usage: audiod gpio | amp | adsp | state | reason | stop | run [SECS] | serve | apr\n");
		return 2;
	}
	pm_init();
	if (!strcmp(argv[1], "gpio")) {
		gpio_show(GPIO_AMP_RST, "amp reset");
		gpio_show(GPIO_SDA, "i2c sda");
		gpio_show(GPIO_SCL, "i2c scl");
		return 0;
	}
	if (!strcmp(argv[1], "amp"))
		return cmd_amp();
	if (smem_init())
		return 1;
	if (!strcmp(argv[1], "adsp"))
		return cmd_adsp();
	if (!strcmp(argv[1], "state")) {
		smp2p_show();
		return 0;
	}
	if (!strcmp(argv[1], "apr"))
		return cmd_apr();
	if (!strcmp(argv[1], "reason")) {
		print_reason();
		return 0;
	}
	if (!strcmp(argv[1], "stop"))
		return cmd_stop();
	if (!strcmp(argv[1], "run"))
		return cmd_run(argc > 2 ? (unsigned)atoi(argv[2]) : 120, false);
	if (!strcmp(argv[1], "serve"))
		return cmd_run(0, true);
	fprintf(stderr, "audiod: unknown command %s\n", argv[1]);
	return 2;
}
