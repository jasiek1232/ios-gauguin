/*
 * GLINK over SMEM with the audio DSP (Linux qcom_glink_native.c +
 * qcom_glink_smem.c), polled, several channels by name. After wland's
 * glink.c/link.c (ios-flame, MIT), with SMEM host 2 and gauguin's IPCC
 * doorbell for the ADSP edge (live DT glink_adsp: mboxes <&ipcc 3 0>).
 *
 * Remote opens are acked (as Linux does); only channels we asked for with
 * adsp_link_want() are opened from our side and get our intents.
 */
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "adsp_link.h"
#include "pmem.h"
#include "smem.h"

#define SMEM_HOST_ADSP	2u
#define DESC_ITEM	478u
#define FIFO_TX_ITEM	479u	/* ours: apps -> adsp */
#define FIFO_RX_ITEM	480u	/* the DSP's */
#define IPCC		0x00408000ull
#define IPCC_SEND_ID	0x0c
#define IPCC_LPASS	3u
#define IPCC_SIG_GLINK	0u

enum {
	CMD_VERSION = 0, CMD_VERSION_ACK, CMD_OPEN, CMD_CLOSE, CMD_OPEN_ACK, CMD_INTENT, CMD_RX_DONE,
	CMD_RX_INTENT_REQ, CMD_RX_INTENT_REQ_ACK, CMD_TX_DATA, CMD_CLOSE_ACK = 11, CMD_TX_DATA_CONT,
	CMD_READ_NOTIF, CMD_RX_DONE_W_REUSE, CMD_SIGNALS,
};
#define FEAT_INTENT_REUSE 1u
#define N_INTENTS	16
#define INTENT_SIZE	4096u

static uint64_t desc, tx_fifo, rx_fifo;
static uint32_t tx_len, rx_len;
#define TX_TAIL	(desc + 0)
#define TX_HEAD	(desc + 4)
#define RX_TAIL	(desc + 8)
#define RX_HEAD	(desc + 12)

#define MAX_CH		8
#define MAX_RINTENTS	64
struct chan {
	char name[32];
	uint16_t lcid, rcid;
	int want, remote_open, local_open, open_acked;
	struct { uint32_t size, iid; int busy; } ri[MAX_RINTENTS];
	int nri;
	adsp_rx_t cb;
	unsigned tx, rx, rx_done;	/* packets sent, received; our packets the DSP has released */
};
static struct chan ch[MAX_CH];
static int nch, version_done, intent_req_acked;
static uint8_t rxbuf[65536];
static uint32_t rxoff;
int adsp_link_verbose = 1;

static uint64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static uint64_t t0;
uint64_t adsp_link_ms(void)
{
	if (!t0)
		t0 = now_ms();
	return now_ms() - t0;
}
#define LOG(...) do { if (adsp_link_verbose) { printf("[%6llu] ", (unsigned long long)adsp_link_ms()); printf(__VA_ARGS__); } } while (0)

static void kick(void)
{
	wr32(IPCC + IPCC_SEND_ID, (IPCC_LPASS << 16) | IPCC_SIG_GLINK);
}

static uint32_t tx_write(uint32_t head, const uint8_t *data, size_t n)
{
	for (size_t i = 0; i < n; i += 4) {	/* device memory: whole words */
		uint32_t w;
		memcpy(&w, data + i, 4);
		wr32(tx_fifo + head, w);
		head += 4;
		if (head >= tx_len)
			head -= tx_len;
	}
	return head;
}

static int send_cmd(uint16_t cmd, uint16_t p1, uint32_t p2, const void *data, size_t len)
{
	static uint8_t buf[8 + 8 + 8192 + 8];
	size_t n = 8 + len, padded = (n + 7) & ~(size_t)7;
	if (padded > sizeof(buf))
		return -1;
	memset(buf, 0, padded);
	memcpy(buf, &cmd, 2);
	memcpy(buf + 2, &p1, 2);
	memcpy(buf + 4, &p2, 4);
	if (len)
		memcpy(buf + 8, data, len);
	uint32_t head = rd32(TX_HEAD), tail = rd32(TX_TAIL);
	uint32_t avail = tail <= head ? tx_len - head + tail : tail - head;
	if (avail < padded + 16)
		return -1;
	head = tx_write(head, buf, padded);
	__asm__ volatile("dsb sy" ::: "memory");
	wr32(TX_HEAD, head);
	kick();
	return 0;
}

static void rx_peek(void *buf, size_t off, size_t len)
{
	uint32_t t = rd32(RX_TAIL) + (uint32_t)off;
	if (t >= rx_len)
		t -= rx_len;
	uint8_t *b = buf;
	for (size_t i = 0; i < len; i++) {
		uint32_t w = rd32(rx_fifo + (t & ~3u));
		b[i] = (uint8_t)(w >> (8 * (t & 3)));
		if (++t >= rx_len)
			t = 0;
	}
}

static void rx_advance(size_t len)
{
	uint32_t t = rd32(RX_TAIL) + (uint32_t)len;
	if (t >= rx_len)
		t -= rx_len;
	wr32(RX_TAIL, t);
}

static size_t rx_avail(void)
{
	uint32_t head = rd32(RX_HEAD), tail = rd32(RX_TAIL);
	return head < tail ? rx_len - tail + head : head - tail;
}

static struct chan *by_name(const char *name)
{
	for (int i = 0; i < nch; i++)
		if (!strcmp(ch[i].name, name))
			return &ch[i];
	return NULL;
}

static struct chan *by_rcid(uint16_t rcid)
{
	for (int i = 0; i < nch; i++)
		if (ch[i].remote_open && ch[i].rcid == rcid)
			return &ch[i];
	return NULL;
}

static struct chan *by_lcid(uint16_t lcid)
{
	for (int i = 0; i < nch; i++)
		if (ch[i].lcid == lcid)
			return &ch[i];
	return NULL;
}

static struct chan *add(const char *name)
{
	struct chan *c = by_name(name);
	if (c || nch >= MAX_CH)
		return c;
	c = &ch[nch];
	memset(c, 0, sizeof(*c));
	strncpy(c->name, name, sizeof(c->name) - 1);
	c->lcid = (uint16_t)(nch + 1);
	nch++;
	return c;
}

static void local_open(struct chan *c)
{
	size_t n = strlen(c->name) + 1;
	send_cmd(CMD_OPEN, c->lcid, (uint32_t)n, c->name, n);
	c->local_open = 1;
	LOG("glink: > OPEN lcid %u \"%s\"\n", c->lcid, c->name);
}

static void advertise_intents(struct chan *c)
{
	uint32_t p[N_INTENTS * 2];
	for (int i = 0; i < N_INTENTS; i++) {
		p[2 * i] = INTENT_SIZE;
		p[2 * i + 1] = (uint32_t)i + 1;
	}
	send_cmd(CMD_INTENT, c->lcid, N_INTENTS, p, sizeof(p));
}

int adsp_link_want(const char *name, adsp_rx_t cb)
{
	struct chan *c = add(name);
	if (!c)
		return -1;
	c->want = 1;
	c->cb = cb;
	if (c->remote_open && !c->local_open)
		local_open(c);
	return 0;
}

int adsp_link_is_open(const char *name)
{
	struct chan *c = by_name(name);
	return c && c->remote_open && c->open_acked;
}

void adsp_link_list(void)
{
	for (int i = 0; i < nch; i++) {
		uint32_t lo = 0xffffffffu, hi = 0;
		int busy = 0;
		for (int k = 0; k < ch[i].nri; k++) {
			lo = ch[i].ri[k].size < lo ? ch[i].ri[k].size : lo;
			hi = ch[i].ri[k].size > hi ? ch[i].ri[k].size : hi;
			busy += ch[i].ri[k].busy;
		}
		printf("glink: channel \"%s\": lcid %u rcid %u remote %s, ours %s%s, remote intents %d (%u-%u bytes, %d busy), "
		       "sent %u, released %u, received %u\n",
		       ch[i].name, ch[i].lcid, ch[i].rcid, ch[i].remote_open ? "open" : "-", ch[i].local_open ? "open" : "-",
		       ch[i].open_acked ? " (acked)" : "", ch[i].nri, ch[i].nri ? lo : 0, hi, busy, ch[i].tx, ch[i].rx_done,
		       ch[i].rx);
	}
}

/* one command from the FIFO; 0 if incomplete */
static int rx_one(void)
{
	size_t avail = rx_avail();
	if (avail < 8)
		return 0;
	uint8_t h[16];
	rx_peek(h, 0, 8);
	uint16_t cmd, p1;
	uint32_t p2;
	memcpy(&cmd, h, 2);
	memcpy(&p1, h + 2, 2);
	memcpy(&p2, h + 4, 4);
	size_t adv = 8;
	struct chan *c;

	switch (cmd) {
	case CMD_VERSION:
		LOG("glink: < VERSION %u features %#x\n", p1, p2);
		send_cmd(CMD_VERSION_ACK, 1, p2 & FEAT_INTENT_REUSE, NULL, 0);
		if (!version_done)
			send_cmd(CMD_VERSION, 1, FEAT_INTENT_REUSE, NULL, 0);
		break;
	case CMD_VERSION_ACK:
		LOG("glink: < VERSION_ACK %u features %#x\n", p1, p2);
		version_done = 1;
		break;
	case CMD_OPEN: {
		size_t nl = (p2 + 7) & ~7u;
		if (avail < 8 + nl)
			return 0;
		char name[32] = { 0 };
		rx_peek(name, 8, p2 < 31 ? p2 : 31);
		adv += nl;
		LOG("glink: < OPEN rcid %u \"%s\"\n", p1, name);
		send_cmd(CMD_OPEN_ACK, p1, 0, NULL, 0);
		c = add(name);
		if (c) {
			c->rcid = p1;
			c->remote_open = 1;
			c->nri = 0;
			if (c->want && !c->local_open)
				local_open(c);
		}
		break;
	}
	case CMD_OPEN_ACK:
		c = by_lcid(p1);
		LOG("glink: < OPEN_ACK lcid %u (%s)\n", p1, c ? c->name : "?");
		if (c && !c->open_acked) {
			c->open_acked = 1;
			advertise_intents(c);
		}
		break;
	case CMD_CLOSE:
		c = by_rcid(p1);
		LOG("glink: < CLOSE rcid %u (%s)\n", p1, c ? c->name : "?");
		send_cmd(CMD_CLOSE_ACK, p1, 0, NULL, 0);
		if (c)
			c->remote_open = c->nri = 0;
		break;
	case CMD_CLOSE_ACK:
		LOG("glink: < CLOSE_ACK %u\n", p1);
		break;
	case CMD_INTENT: {
		size_t len = 8 + (size_t)p2 * 8;
		if (avail < len)
			return 0;
		c = by_rcid(p1);
		for (uint32_t i = 0; i < p2; i++) {
			uint32_t pr[2];
			rx_peek(pr, 8 + i * 8, 8);
			if (c && c->nri < MAX_RINTENTS) {
				c->ri[c->nri].size = pr[0];
				c->ri[c->nri].iid = pr[1];
				c->ri[c->nri].busy = 0;
				c->nri++;
			}
		}
		if (adsp_link_verbose > 1)
			LOG("glink: < INTENT rcid %u x%u\n", p1, p2);
		adv = (len + 7) & ~7u;
		break;
	}
	case CMD_RX_DONE:
	case CMD_RX_DONE_W_REUSE:
		c = by_rcid(p1);
		if (!c)
			break;
		c->rx_done++;
		for (int i = 0; i < c->nri; i++)
			if (c->ri[i].iid == p2) {
				if (cmd == CMD_RX_DONE)
					c->ri[i] = c->ri[--c->nri];
				else
					c->ri[i].busy = 0;
				break;
			}
		break;
	case CMD_RX_INTENT_REQ:
		c = by_rcid(p1);
		if (c && c->local_open) {
			static uint32_t next_iid = 100;
			uint32_t p[2] = { p2 > INTENT_SIZE ? p2 : INTENT_SIZE, next_iid++ };
			send_cmd(CMD_INTENT, c->lcid, 1, p, sizeof(p));
			send_cmd(CMD_RX_INTENT_REQ_ACK, c->lcid, 1, NULL, 0);
		} else {
			send_cmd(CMD_RX_INTENT_REQ_ACK, 0, 0, NULL, 0);
		}
		break;
	case CMD_RX_INTENT_REQ_ACK:
		intent_req_acked = 1;
		break;
	case CMD_TX_DATA:
	case CMD_TX_DATA_CONT: {
		if (avail < 16)
			return 0;
		rx_peek(h, 0, 16);
		uint32_t chunk, left;
		memcpy(&chunk, h + 8, 4);
		memcpy(&left, h + 12, 4);
		size_t len = 16 + chunk;
		if (avail < len)
			return 0;
		if (rxoff + chunk <= sizeof(rxbuf))
			rx_peek(rxbuf + rxoff, 16, chunk);
		rxoff += chunk;
		adv = (len + 7) & ~7u;
		if (!left) {
			rx_advance(adv);
			uint32_t n = rxoff;
			rxoff = 0;
			c = by_rcid(p1);
			if (c)
				c->rx++;
			if (c && c->local_open)
				send_cmd(CMD_RX_DONE_W_REUSE, c->lcid, p2, NULL, 0);
			if (c && c->cb && n <= sizeof(rxbuf))
				c->cb(rxbuf, n);
			else
				LOG("glink: < %u bytes on rcid %u (%s), no reader\n", n, p1, c ? c->name : "?");
			return 1;
		}
		break;
	}
	case CMD_READ_NOTIF:
		kick();
		break;
	case CMD_SIGNALS:
		LOG("glink: < SIGNALS rcid %u %#x\n", p1, p2);
		break;
	default:
		LOG("glink: < unknown cmd %u (%u %#x); dropping the FIFO\n", cmd, p1, p2);
		adv = avail;
		break;
	}
	rx_advance(adv);
	return 1;
}

int adsp_link_poll(unsigned ms)
{
	uint64_t end = now_ms() + ms;
	int n = 0;
	do {
		while (rx_one())
			n++;
		if (ms)
			delay_ms(1);
	} while (now_ms() < end);
	return n;
}

int adsp_link_init(void)
{
	if (smem_alloc(SMEM_HOST_ADSP, DESC_ITEM, 32, &desc) ||
	    smem_alloc(SMEM_HOST_ADSP, FIFO_TX_ITEM, 16384, &tx_fifo) ||
	    smem_get(SMEM_HOST_ADSP, FIFO_TX_ITEM, &tx_fifo, &tx_len)) {
		fprintf(stderr, "glink: smem items\n");
		return -1;
	}
	if (smem_get(SMEM_HOST_ADSP, FIFO_RX_ITEM, &rx_fifo, &rx_len)) {
		fprintf(stderr, "glink: the DSP has no rx fifo (item 480): not booted?\n");
		return -1;
	}
	/* as Linux qcom_glink_smem_register: our ends of both pipes start over */
	wr32(RX_TAIL, 0);
	wr32(TX_HEAD, 0);
	LOG("glink: desc %llx tx fifo %llx (%u) rx fifo %llx (%u); tx %u/%u rx %u/%u\n", (unsigned long long)desc,
	    (unsigned long long)tx_fifo, tx_len, (unsigned long long)rx_fifo, rx_len, rd32(TX_TAIL), rd32(TX_HEAD),
	    rd32(RX_TAIL), rd32(RX_HEAD));
	send_cmd(CMD_VERSION, 1, FEAT_INTENT_REUSE, NULL, 0);
	return 0;
}

static int find_intent(struct chan *c, uint32_t len)
{
	int best = -1;
	for (int i = 0; i < c->nri; i++)
		if (!c->ri[i].busy && c->ri[i].size >= len && (best < 0 || c->ri[i].size < c->ri[best].size))
			best = i;
	return best;
}

int adsp_link_send(const char *name, const void *data, uint32_t len)
{
	struct chan *c = by_name(name);
	if (!c || !c->remote_open || !c->open_acked)
		return -1;
	uint64_t end = now_ms() + 3000;
	int i, asked = 0;
	while ((i = find_intent(c, len)) < 0) {
		if (!asked || intent_req_acked) {
			if (asked > 3)
				goto fail;
			intent_req_acked = 0;
			send_cmd(CMD_RX_INTENT_REQ, c->lcid, len, NULL, 0);
			asked++;
		}
		if (now_ms() > end)
			goto fail;
		adsp_link_poll(1);
	}
	c->ri[i].busy = 1;
	const uint8_t *d = data;
	for (uint32_t off = 0; off < len;) {
		uint32_t chunk = len - off > 8192 ? 8192 : len - off;
		static uint8_t b[8 + 8192];
		uint32_t hdr[2] = { chunk, len - off - chunk };
		memcpy(b, hdr, 8);
		memcpy(b + 8, d + off, chunk);
		while (send_cmd(off ? CMD_TX_DATA_CONT : CMD_TX_DATA, c->lcid, c->ri[i].iid, b, 8 + chunk)) {
			if (now_ms() > end)
				goto fail;
			adsp_link_poll(1);
		}
		off += chunk;
	}
	c->tx++;
	return 0;
fail:
	printf("glink: cannot send %u bytes on \"%s\" (remote intents %d)\n", len, name, c->nri);
	return -1;
}
