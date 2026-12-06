/*
 * PROBE=touch (gauguin): bring up QUPv3 wrap0 SE0 as an SPI master and talk
 * to the Novatek NT36672C touch controller (TDDI, CS0, mode 0, 8-bit words).
 *
 * Register layout from Linux (GPL) drivers, reimplemented: clk/qcom/gcc-sm6350.c,
 * pinctrl/qcom/pinctrl-sm6350.c, spi/spi-geni-qcom.c, linux/soc/qcom/geni-se.h,
 * and Xiaomi's gauguin nt36672c driver (SPI framing, set_page, reset, chip-id).
 * MMU off, polled. Writes only: GCC branch votes, TLMM config of gpio0-3/21/22,
 * SE0 registers, and the touch IC's own reset/bootloader registers.
 */
#include <stdint.h>
#include "console.h"
#include "device.h"
#include "touchprobe.h"
#include "fdt.h"

#define GCC		0x00100000UL
#define GCC_VOTE	(GCC + 0x52000)		/* wrap0: m_ahb 6, s_ahb 7, core 8, core2x 9, s0 10 */
#define GCC_S0_RCG	(GCC + 0x21148)
#define TLMM		0x0f100000UL
#define SE		0x00880000UL		/* qupv3_se0_spi */

#define SE_STATUS	0x040
#define SE_MCLK		0x048
#define SE_IF_DIS	0x064
#define SE_FW		0x068
#define SE_CLK_SEL	0x07c
#define SPI_CPHA	0x224
#define SPI_LOOP	0x22c
#define SPI_CPOL	0x230
#define SPI_INV		0x24c
#define SPI_DEMUX	0x250
#define SE_DMA		0x258
#define SPI_TRANS_CFG	0x25c
#define SPI_WORD_LEN	0x268
#define SPI_TX_LEN	0x26c
#define SPI_RX_LEN	0x270
#define SE_CMD		0x600
#define SE_CTRL		0x604
#define SE_IRQ		0x610
#define SE_IRQ_EN	0x614
#define SE_IRQ_CLR	0x618
#define SE_TXF		0x700
#define SE_RXF		0x780
#define SE_TXF_ST	0x800
#define SE_RXF_ST	0x804
#define SE_TX_WM	0x80c
#define SE_HW0		0xe24
#define PACK0		0x0007f8feU	/* geni_se_config_packing(8, 4, msb) */
#define PACK1		0x000ffefeU

#define NVT_ENG_RST	0x7fff80U
#define NVT_SWRST_N8	0x3f0feU	/* DT novatek,swrst-n8-addr */
#define NVT_RD_FAST	0x3f310U	/* DT novatek,spi-rd-fast-addr */

static inline uint32_t rd(uintptr_t a)
{
	uint32_t v = *(volatile uint32_t *)a;
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static inline void wr(uintptr_t a, uint32_t v)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)a = v;
	__asm__ volatile("dsb osh" ::: "memory");
}

static uint64_t ticks(void)
{
	uint64_t v;
	__asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(v));
	return v;
}

static void udelay(unsigned us)
{
	uint64_t end = ticks() + (uint64_t)us * 192 / 10;	/* 19.2 MHz */
	while (ticks() < end)
		;
}

static int wait_clear(uintptr_t a, uint32_t mask)
{
	for (int i = 0; i < 10000; i++) {
		if (!(rd(a) & mask))
			return 0;
		udelay(1);
	}
	return -1;
}

static unsigned fifo_depth;
static uint32_t last_irq;

static void gpio_cfg(unsigned n, unsigned func, unsigned pull, unsigned drv_ma, int out, int high)
{
	uintptr_t c = TLMM + 0x1000UL * n;
	if (out)
		wr(c + 4, (rd(c + 4) & ~2U) | (high ? 2U : 0));
	wr(c, (rd(c) & ~0x3ffU) | (func << 2) | pull | ((drv_ma / 2 - 1) << 6) | (out ? 0x200U : 0));
}

static void gpio_set(unsigned n, int high)
{
	uintptr_t io = TLMM + 0x1000UL * n + 4;
	wr(io, (rd(io) & ~2U) | (high ? 2U : 0));
}

static int clocks(void)
{
	wr(GCC_VOTE, rd(GCC_VOTE) | (0x1fU << 6));
	uint32_t dfs = rd(GCC_S0_RCG + 0x14);
	con_hex2("GCC", "vote=", rd(GCC_VOTE), "dfs=", dfs);
	con_hex2(" rcg", "cmd=", rd(GCC_S0_RCG), "cfg=", rd(GCC_S0_RCG + 4));
	if (dfs & 1) {
		uint32_t l0 = rd(GCC_S0_RCG + 0x1c);
		con_hex2(" dfs", "l0=", l0, 0, 0);
		if ((l0 & 0x71f) != 1) {
			con_str("GCC", "DFS level 0 is not XO/1");
			return -1;
		}
	} else {
		wr(GCC_S0_RCG + 4, (rd(GCC_S0_RCG + 4) & ~0x371fU) | 1);	/* XO, div 1 */
		wr(GCC_S0_RCG, rd(GCC_S0_RCG) | 1);
		if (wait_clear(GCC_S0_RCG, 1))
			return con_str("GCC", "RCG update timeout"), -1;
	}
	static const uint32_t br[] = { 0x21004, 0x21008, 0x2100c, 0x21014, 0x21144 };
	for (unsigned i = 0; i < 5; i++)
		/* HW_CTL (bit 1): hardware clock gating, CLK_OFF may read 1 while idle (Linux skips the check) */
		if (!(rd(GCC + br[i]) & 2) && wait_clear(GCC + br[i], 1U << 31)) {
			con_hex2("GCC", "halted=", br[i], "val=", rd(GCC + br[i]));
			return -1;
		}
	return 0;
}

static int se_init(void)
{
	uint32_t fw = rd(SE + SE_FW), hw0 = rd(SE + SE_HW0);
	fifo_depth = (hw0 >> 16) & 0x3f;
	con_hex2("SE0", "fw=", fw, "hw0=", hw0);
	con_hex2(" se0", "status=", rd(SE + SE_STATUS), "ifdis=", rd(SE + SE_IF_DIS));
	if (((fw >> 8) & 0xff) != 1 || (rd(SE + SE_IF_DIS) & 1) || ((hw0 >> 24) & 0x3f) != 32 || fifo_depth < 4) {
		con_str("SE0", "not SPI firmware with 32-bit FIFO");
		return -1;
	}
	if (rd(SE + SE_STATUS) & 1) {
		wr(SE + SE_CTRL, 2);	/* abort a leftover command */
		udelay(1000);
	}
	wr(SE + 0xe18, 0);
	wr(SE + 0xe1c, 0);
	wr(SE + 0x644, 0);
	wr(SE + SE_IRQ_CLR, 0xffffffff);
	wr(SE + 0x648, 0xffffffff);
	wr(SE + SE_DMA, 0);			/* FIFO mode */
	wr(SE + 0x28, rd(SE + 0x28) | 0x7f);
	wr(SE + 0xe30, rd(SE + 0xe30) | 0x0f);
	wr(SE + 0x24, 0x7f);
	wr(SE + 0x20, 1);
	wr(SE + SE_CLK_SEL, 0);
	wr(SE + SE_MCLK, (2U << 4) | 1);	/* 19.2 MHz / 2 = 9.6 MHz (DT: 10 MHz max) */
	wr(SE + 0x254, 0);
	wr(SE + 0x260, PACK0);
	wr(SE + 0x264, PACK1);
	wr(SE + 0x284, PACK0);
	wr(SE + 0x288, PACK1);
	wr(SE + SPI_WORD_LEN, 8 - 4);
	wr(SE + SPI_LOOP, 0);
	wr(SE + SPI_DEMUX, 0);
	wr(SE + SPI_CPHA, 0);
	wr(SE + SPI_CPOL, 0);
	wr(SE + SPI_INV, 0);
	wr(SE + SPI_TRANS_CFG, rd(SE + SPI_TRANS_CFG) & ~2U);
	wr(SE + SE_TX_WM, 0);
	wr(SE + 0x810, 0);
	wr(SE + 0x814, fifo_depth - 2);
	wr(SE + SE_IRQ_EN, 0xffffffff);
	return 0;
}

/* One CS-framed transfer of n bytes: head, then tx[0..n-2]. rx may be 0 (TX only). */
static int xfer_h(uint8_t head, const uint8_t *tx, uint8_t *rx, unsigned n)
{
	unsigned sent = 0, got = 0;
	if (wait_clear(SE + SE_STATUS, 1))
		return -1;
	wr(SE + SE_IRQ_CLR, 0xffffffff);
	wr(SE + SPI_TX_LEN, n);
	if (rx)
		wr(SE + SPI_RX_LEN, n);
	wr(SE + SE_CMD, (rx ? 3U : 1U) << 27);
	for (unsigned spin = 0; spin < 200000 + n * 4; spin++) {
		while (sent < n && (rd(SE + SE_TXF_ST) & 0x0fffffff) < fifo_depth) {
			uint32_t w = 0;
			for (unsigned j = 0; j < 4 && sent < n; j++, sent++)
				w |= (uint32_t)(sent ? tx[sent - 1] : head) << (8 * j);
			wr(SE + SE_TXF, w);
		}
		unsigned c = rd(SE + SE_RXF_ST) & 0x1ffffff;
		while (c--) {
			uint32_t w = rd(SE + SE_RXF);
			for (unsigned j = 0; j < 4; j++)
				if (rx && got < n)
					rx[got++] = (uint8_t)(w >> (8 * j));
		}
		uint32_t irq = last_irq = rd(SE + SE_IRQ);
		if ((irq & 1) && sent == n && (!rx || got == n)) {
			wr(SE + SE_IRQ_CLR, irq);
			return 0;
		}
		if (irq & ((1U << 1) | (1U << 2) | (1U << 3) | (1U << 24) | (1U << 25) | (1U << 28) | (1U << 29)))
			break;
		udelay(1);
	}
	wr(SE + SE_CTRL, 2);	/* abort */
	udelay(1000);
	wr(SE + SE_IRQ_CLR, 0xffffffff);
	return -1;
}

static int xfer(const uint8_t *tx, uint8_t *rx, unsigned n)
{
	return xfer_h(tx[0], tx + 1, rx, n);
}

static int nvt_write(const uint8_t *buf, unsigned n)	/* buf[0] = offset in page */
{
	uint8_t t[8];
	for (unsigned i = 0; i < n; i++)
		t[i] = buf[i];
	t[0] |= 0x80;
	return xfer(t, 0, n);
}

static int set_page(uint32_t a)
{
	uint8_t b[3] = { 0xff, (uint8_t)(a >> 15), (uint8_t)(a >> 7) };
	return nvt_write(b, 3);
}

static int write_addr(uint32_t a, uint8_t v)
{
	uint8_t b[2] = { (uint8_t)(a & 0x7f), v };
	if (set_page(a))
		return -1;
	return nvt_write(b, 2);
}

/* n data bytes from offset (a & 0x7f) of the current page: wire = cmd, dummy, data */
static int nvt_read(uint32_t a, uint8_t *out, unsigned n)
{
	uint8_t t[72] = { 0 }, r[72];
	if (n + 2 > sizeof(t))
		return -1;
	t[0] = a & 0x7f;
	if (xfer(t, r, n + 2))
		return -1;
	for (unsigned i = 0; i < n; i++)
		out[i] = r[i + 2];
	return 0;
}

static uint32_t be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void show(const char *label, int err, const uint8_t *b, unsigned n)
{
	if (err) {
		con_hex2(label, "XFER FAIL irq=", last_irq, "st=", rd(SE + SE_STATUS));
		return;
	}
	for (unsigned i = 0; i < n; i += 8)
		con_hex2(i ? " " : label, "", be32(b + i), "", be32(b + i + 4));
}

/* ---- firmware download (Xiaomi nt36672c driver, hw_crc path; NT36675 map, hw_crc 2) ---- */
#define EVBUF		0x22d00U
#define BOOT_RDY	0x3f10dU
#define BLD_CRC_EN	0x3f30eU
#define BLD_ILM_DLM_CRC	0x3f133U
#define CHUNK		(63 * 1024)

struct part { uint32_t sram, size, bin, crc; };

static uint32_t le32(const uint8_t *p)
{
	return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int parse(const uint8_t *fw, uint32_t len, struct part *p, int max)
{
	uint32_t end = le32(fw), info = 0;
	for (uint32_t pos = 0x30; pos < end; pos += 16)
		info++;
	unsigned ovly = (fw[0x28] & 0x10) ? (fw[0x28] & 0x0f) : 0;
	int n = 2 + info + ovly;
	if (n > max || end > 0x1000)
		return -1;
	for (int l = 0; l < n; l++) {
		const uint8_t *q;
		if (l < 2) {
			p[l].bin = le32(fw + l * 12);
			p[l].sram = le32(fw + 4 + l * 12);
			p[l].size = le32(fw + 8 + l * 12);
			p[l].crc = le32(fw + 0x18 + l * 4);
			continue;
		}
		q = l < 2 + (int)info ? fw + 0x30 + 16 * (l - 2) : fw + p[1].bin + 16 * (l - 2 - info);
		p[l].sram = le32(q);
		p[l].size = le32(q + 4);
		p[l].bin = le32(q + 8);
		p[l].crc = le32(q + 12);
		if (p[l].bin + p[l].size + 1 > len)
			return -1;
	}
	return n;
}

static int bootloader_reset(void)
{
	int e = write_addr(NVT_SWRST_N8, 0x69);
	udelay(5000);
	return e | write_addr(NVT_RD_FAST, 0x00);
}

static int crc_bank(uint32_t des, uint32_t sram, uint32_t lenaddr, uint32_t size, uint32_t gaddr, uint32_t crc)
{
	uint8_t a[4] = { des & 0x7f, (uint8_t)sram, (uint8_t)(sram >> 8), (uint8_t)(sram >> 16) };
	uint8_t b[4] = { lenaddr & 0x7f, (uint8_t)size, (uint8_t)(size >> 8), (uint8_t)((size >> 16) & 1) };
	uint8_t c[5] = { gaddr & 0x7f, (uint8_t)crc, (uint8_t)(crc >> 8), (uint8_t)(crc >> 16), (uint8_t)(crc >> 24) };
	return set_page(des) || nvt_write(a, 4) || nvt_write(b, 4) || nvt_write(c, 5);
}

static int reset_state(uint8_t want, int tries, uint8_t *last)
{
	uint8_t b[2];
	if (set_page(EVBUF | 0x60))
		return -1;
	for (int i = 0; i < tries; i++) {
		if (!nvt_read(0x60, b, 1)) {
			*last = b[0];
			if (b[0] >= want && b[0] <= 0xaf)
				return 0;
		}
		udelay(10000);
	}
	return -1;
}

static int download(const uint8_t *fw, uint32_t len)
{
	struct part p[24];
	int n = parse(fw, len, p, 24);
	con_hex2("FWBIN", "parts=", (uint32_t)n, "ver/bar=", ((uint32_t)fw[0x1f000] << 8) | fw[0x1f001]);
	if (n < 2)
		return -1;
	for (int t = 0; t < 3; t++) {
		uint64_t t0 = ticks();
		int e = bootloader_reset();
		for (int l = 0; l < n && !e; l++) {
			if (!p[l].size)
				continue;	/* reserved partition (vendor driver skips size 0) */
			uint32_t left = p[l].size + 1, sram = p[l].sram, bin = p[l].bin;
			while (left && !e) {
				uint32_t c = left > CHUNK ? CHUNK : left;
				e = set_page(sram) || xfer_h(0x80 | (sram & 0x7f), fw + bin, 0, c + 1);
				sram += c; bin += c; left -= c;
			}
		}
		uint32_t wms = (uint32_t)((ticks() - t0) / 19200);
		e = e || crc_bank(0x3f128, p[0].sram, 0x3f118, p[0].size, 0x3f100, p[0].crc);
		e = e || crc_bank(0x3f12c, p[1].sram, 0x3f130, p[1].size, 0x3f104, p[1].crc);
		uint8_t v[2] = { 0 }, st = 0;
		e = e || set_page(BLD_CRC_EN) || nvt_read(BLD_CRC_EN, v, 1);
		uint8_t en[2] = { BLD_CRC_EN & 0x7f, (uint8_t)(v[0] | 0x80) };
		e = e || nvt_write(en, 2);
		uint8_t c60[2] = { 0x60, 0x00 }, c50[2] = { 0x50, 0xae };
		e = e || set_page(EVBUF) || nvt_write(c60, 2) || nvt_write(c50, 2);
		e = e || write_addr(BOOT_RDY, 1);
		udelay(5000);
		int r = e ? -1 : reset_state(0xa0, 50, &st);
		uint8_t crcf[2] = { 0 };
		if (r) {
			set_page(BLD_ILM_DLM_CRC);
			nvt_read(BLD_ILM_DLM_CRC, crcf, 1);
		}
		con_hex2("DOWNLD", "err/ms=", ((uint32_t)(e & 0xff) << 24) | wms, "state/crc=", ((uint32_t)st << 8) | crcf[0]);
		if (!r)
			return 0;
	}
	return -1;
}

static void dot(int x, int y, uint32_t c)
{
	for (int dy = -12; dy <= 12; dy++)
		for (int dx = -12; dx <= 12; dx++) {
			int px = x + dx, py = y + dy;
			if (px >= 0 && px < FB_W && py >= 0 && py < FB_H)
				con_fb[py * (FB_STRIDE / 4) + px] = c;
		}
}

static void touch_loop(void)
{
	uint8_t b[70];
	unsigned frames = 0, errs = 0, shown = 0, edges = 0;
	uint64_t end = ticks() + 19200000ULL * 600;	/* 10 min */
	/*
	 * Touch IRQ (gpio22, rising edge) latched by the TLMM without routing it
	 * anywhere: RAW_STATUS_EN (bit 4), rising edge (detection 1, polarity 1),
	 * interrupt enable (bit 0) off. Read one report per edge, like the vendor's
	 * threaded IRQ handler.
	 */
	uintptr_t icfg = TLMM + 0x16008, ist = TLMM + 0x1600c;
	wr(icfg, (rd(icfg) & ~0xffU) | (1U << 4) | (1U << 2) | (1U << 1));
	wr(ist, 0);
	set_page(EVBUF);
	while (ticks() < end) {
		if (!(rd(ist) & 1)) {
			udelay(500);
			continue;
		}
		wr(ist, 0);
		edges++;
		if (nvt_read(EVBUF, b, 65)) {
			errs++;
			udelay(10000);
			continue;
		}
		frames++;
		for (int i = 0; i < 10; i++) {
			const uint8_t *r = b + 6 * i;
			unsigned id = r[0] >> 3, stt = r[0] & 7;
			if (!id || id > 10 || (stt != 1 && stt != 2))
				continue;
			int x = (r[1] << 4) | (r[3] >> 4), y = (r[2] << 4) | (r[3] & 0x0f);
			if (x >= FB_W || y >= FB_H)
				continue;
			static const uint32_t col[] = { WHITE, YELLOW, GREEN, BLUE, 0xffff00ffU };
			dot(x, y, col[id % 5]);
			if (shown < 12 && con_rows_left() > 2) {
				con_hex2("TOUCH", "id/st=", (id << 8) | stt, "x/y=", ((uint32_t)x << 16) | (uint32_t)y);
				shown++;
			}
		}
	}
	con_hex2("LOOP", "frames=", frames, "errs=", errs);
	con_hex2(" loop", "edges=", edges, 0, 0);
}

void probe_touch(uint64_t dtb)
{
	static const unsigned pins[] = { 0, 1, 2, 3, 21, 22 };
	for (unsigned i = 0; i < 6; i += 2)
		con_hex2("TLMM", "a=", rd(TLMM + 0x1000UL * pins[i]), "b=", rd(TLMM + 0x1000UL * pins[i + 1]));
	if (clocks() || se_init())
		return;
	gpio_cfg(0, 2, 0, 6, 0, 0);	/* MISO */
	gpio_cfg(1, 2, 0, 6, 0, 0);	/* MOSI */
	gpio_cfg(2, 1, 0, 6, 0, 0);	/* CLK */
	gpio_cfg(3, 1, 0, 6, 0, 0);	/* CS0 */
	gpio_cfg(22, 0, 0, 2, 0, 0);	/* touch IRQ: input */

	/* Vendor probe order: reset low, eng reset, reset high, then chip id. */
	gpio_cfg(21, 0, 0, 2, 1, 0);
	udelay(1000);
	int e = write_addr(NVT_ENG_RST, 0x5a);
	udelay(1000);
	gpio_set(21, 1);
	udelay(10000);
	uint8_t id[8] = { 0 };
	e |= bootloader_reset();
	e |= set_page(0x1f600) || nvt_read(0x1f64e, id, 8);
	show("CHIPID", e, id, 8);
	if (e || id[0] != 0x0c || id[3] != 0x72 || id[4] != 0x66 || id[5] != 0x03) {
		con_str("TOUCH", "not NT36672C (0C/72/66/03), stopping");
		return;
	}

	uint64_t rs = 0, re = 0;
	if (!fdt_chosen_u64(dtb, "linux,initrd-start", &rs) || !fdt_chosen_u64(dtb, "linux,initrd-end", &re) ||
	    re - rs < 0x20000 || re - rs > 0x40000) {
		con_hex2("FW", "no firmware ramdisk len=", (uint32_t)(re - rs), 0, 0);
		return;
	}
	if (download((const uint8_t *)(uintptr_t)rs, (uint32_t)(re - rs))) {
		con_str("TOUCH", "firmware did not boot");
		return;
	}
	uint8_t fi[24] = { 0 };
	e = set_page(EVBUF | 0x78) || nvt_read(EVBUF | 0x78, fi, 16);
	show("FWINFO", e, fi, 16);
	con_hex2(" fw", "ver+bar=", (uint32_t)fi[0] + fi[1], "absx/y=", ((uint32_t)fi[4] << 24) | ((uint32_t)fi[5] << 16) | ((uint32_t)fi[6] << 8) | fi[7]);
	con_str("TOUCH", "touch the screen: dots + coordinates, 10 min");
	touch_loop();
}
