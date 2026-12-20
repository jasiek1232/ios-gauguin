/*
 * QRTR on the audio DSP's IPCRTR GLINK channel, and the pd-mapper for its
 * protection domains. Provides wland's link.h API (qrtr_send,
 * qrtr_new_server, link_ms, link_stats) so ios-flame's tftp.c and qmi.c
 * build unchanged against it (the workflow points tftp.c's read-write folder
 * at /var/local/fw/adsp-rw).
 *
 * pd-mapper table: the DSP's own adspr.jsn, adspua.jsn, adsps.jsn
 * (/var/local/fw/modem): root_pd, audio_pd and sensor_pd, instance 74; tms/
 * servreg in each, avs/audio in audio_pd.
 */
#include <stdio.h>
#include <string.h>
#include "adsp_link.h"
#include "link.h"
#include "qmi.h"
#include "qrtr_adsp.h"
#include "tftp.h"

#define CHAN		"IPCRTR"
#define PDMAPPER_SERVICE 0x40
#define PDMAPPER_PORT	0x11
#define GET_DOMAIN_LIST	0x21
#define PFR		0x24

/*
 * Client of the DSP's service-registry notifier (Linux pdr_interface.c / audio_notifier.c): register
 * as a listener for a PD's path, which answers with its current state; state changes come as
 * indications that must be acked.
 */
#define SERVREG_SERVICE	0x42
#define SERVREG_INSTANCE 74
#define SERVREG_PORT	0x13
#define SERVREG_REGISTER_LISTENER 0x20
#define SERVREG_STATE_UPDATED	0x22
#define SERVREG_SET_ACK		0x23
static uint32_t sreg_node, sreg_port;
static int sreg_known;

unsigned link_stats[4];
int verbose_link = 1;
static uint32_t remote_node = 5;	/* until the DSP's HELLO says */
static int hello_seen;

uint64_t link_ms(void)
{
	return adsp_link_ms();
}

int qrtr_send(uint32_t type, uint32_t src_port, uint32_t dst_node, uint32_t dst_port, const void *payload, uint32_t len)
{
	static uint8_t b[65536 + 64];
	struct qrtr_hdr hd = {
		.version = 1, .type = type, .src_node = QRTR_NODE_APPS, .src_port = src_port,
		.confirm_rx = 0, .size = len, .dst_node = dst_node, .dst_port = dst_port,
	};
	uint32_t padded = (len + 3) & ~3u;
	if (sizeof(hd) + padded > sizeof(b))
		return -1;
	memcpy(b, &hd, sizeof(hd));
	memcpy(b + sizeof(hd), payload, len);
	memset(b + sizeof(hd) + len, 0, padded - len);
	return adsp_link_send(CHAN, b, (uint32_t)(sizeof(hd) + padded));
}

int qrtr_new_server(uint32_t service, uint32_t version, uint32_t instance, uint32_t port)
{
	uint32_t pkt[5] = { QRTR_TYPE_NEW_SERVER, service, (version & 0xff) | (instance << 8), QRTR_NODE_APPS, port };
	return qrtr_send(QRTR_TYPE_NEW_SERVER, QRTR_PORT_CTRL, remote_node, QRTR_PORT_CTRL, pkt, sizeof(pkt));
}

int qrtr_resume_tx(const struct qrtr_hdr *h)
{
	uint32_t pkt[5] = { QRTR_TYPE_RESUME_TX, h->dst_node, h->dst_port, 0, 0 };
	return qrtr_send(QRTR_TYPE_RESUME_TX, h->dst_port, h->src_node, h->src_port, pkt, sizeof(pkt));
}

static const struct { const char *service, *domain; uint32_t instance; } db[] = {
	{ "tms/servreg", "msm/adsp/root_pd", 74 },
	{ "tms/servreg", "msm/adsp/audio_pd", 74 },
	{ "tms/servreg", "msm/adsp/sensor_pd", 74 },
	{ "avs/audio", "msm/adsp/audio_pd", 74 },
};

static void pdmapper_handle(const struct qrtr_hdr *h, const uint8_t *d, uint32_t n)
{
	struct qmi_msg m;
	struct qmi_buf q;
	if (qmi_parse(d, n, &m) || m.type != QMI_REQUEST)
		return;
	qmi_start(&q, QMI_RESPONSE, m.txn, m.id);
	if (m.id == PFR) {
		uint16_t l1 = 0, l2 = 0;
		const uint8_t *svc = qmi_get(&m, 1, &l1), *why = qmi_get(&m, 2, &l2);
		printf("[%6llu] pd-mapper: PD FAILURE \"%.*s\": %.*s\n", (unsigned long long)link_ms(), svc ? l1 : 0,
		       svc ? (const char *)svc : "", why ? l2 : 0, why ? (const char *)why : "");
		qmi_tlv_result(&q, 0, 0);
	} else if (m.id != GET_DOMAIN_LIST) {
		qmi_dump(&m);
		qmi_tlv_result(&q, 1, 0x47);
	} else {
		uint16_t l = 0;
		const uint8_t *p = qmi_get(&m, 1, &l);
		char name[80] = { 0 };
		uint32_t offset = 0;
		if (p)
			memcpy(name, p, l < 79 ? l : 79);
		qmi_get_u32(&m, 0x10, &offset);
		uint8_t list[512];
		size_t o = 1;
		uint16_t total = 0;
		list[0] = 0;
		for (unsigned i = 0; i < sizeof(db) / sizeof(db[0]); i++) {
			if (strcmp(db[i].service, name))
				continue;
			if (total++ < offset)
				continue;
			uint8_t nl = (uint8_t)strlen(db[i].domain);
			list[o++] = nl;
			memcpy(list + o, db[i].domain, nl);
			o += nl;
			memcpy(list + o, &db[i].instance, 4);
			o += 4;
			list[o++] = 0;
			memset(list + o, 0, 4);
			o += 4;
			list[0]++;
		}
		printf("[%6llu] pd-mapper: \"%s\" -> %u domain(s)\n", (unsigned long long)link_ms(), name, total);
		qmi_tlv_result(&q, 0, 0);
		qmi_tlv(&q, 0x10, &total, 2);
		uint16_t rev = 1;
		qmi_tlv(&q, 0x11, &rev, 2);
		qmi_tlv(&q, 0x12, list, (uint16_t)o);
	}
	qrtr_send(QRTR_TYPE_DATA, PDMAPPER_PORT, h->src_node, h->src_port, q.b, (uint32_t)qmi_finish(&q));
}

static const char *pd_state(uint32_t v)
{
	switch (v) {
	case 0x0fffffff: return "DOWN";
	case 0x1fffffff: return "UP";
	case 0x2fffffff: return "EARLY DOWN";
	case 0x7fffffff: return "UNINIT";
	default: return "?";
	}
}

int qrtr_servreg_ready(void)
{
	return sreg_known;
}

int qrtr_servreg_listen(const char *path)
{
	static uint16_t txn = 1;
	struct qmi_buf q;
	if (!sreg_known)
		return -1;
	qmi_start(&q, QMI_REQUEST, txn++, SERVREG_REGISTER_LISTENER);
	qmi_tlv_u8(&q, 1, 1);
	qmi_tlv(&q, 2, path, (uint16_t)strlen(path));
	printf("[%6llu] servreg: listen to \"%s\" (txn %u)\n", (unsigned long long)link_ms(), path, txn - 1);
	return qrtr_send(QRTR_TYPE_DATA, SERVREG_PORT, sreg_node, sreg_port, q.b, (uint32_t)qmi_finish(&q));
}

static void servreg_handle(const struct qrtr_hdr *h, const uint8_t *d, uint32_t n)
{
	struct qmi_msg m;
	if (qmi_parse(d, n, &m)) {
		printf("servreg: bad message (%u bytes)\n", n);
		return;
	}
	if (m.type == QMI_RESPONSE && m.id == SERVREG_REGISTER_LISTENER) {
		uint16_t l = 0;
		const uint8_t *r = qmi_get(&m, 2, &l);
		uint16_t res = 0xffff, err = 0xffff;
		if (r && l >= 4) {
			memcpy(&res, r, 2);
			memcpy(&err, r + 2, 2);
		}
		uint32_t st = 0;
		int have = qmi_get_u32(&m, 0x10, &st) == 0;
		printf("[%6llu] servreg: txn %u: result %u error %#x, state %#x %s\n", (unsigned long long)link_ms(), m.txn,
		       res, err, have ? st : 0, have ? pd_state(st) : "(none)");
		return;
	}
	if (m.type == QMI_INDICATION && m.id == SERVREG_STATE_UPDATED) {
		uint32_t st = 0;
		uint16_t l = 0, tid = 0, tl = 0;
		qmi_get_u32(&m, 1, &st);
		const uint8_t *path = qmi_get(&m, 2, &l), *t = qmi_get(&m, 3, &tl);
		if (t && tl >= 2)
			memcpy(&tid, t, 2);
		printf("[%6llu] servreg: \"%.*s\" is now %#x %s (transaction %u): ack\n", (unsigned long long)link_ms(),
		       path ? l : 0, path ? (const char *)path : "", st, pd_state(st), tid);
		struct qmi_buf q;
		static uint16_t atxn = 0x100;
		qmi_start(&q, QMI_REQUEST, atxn++, SERVREG_SET_ACK);
		qmi_tlv(&q, 1, path ? path : (const uint8_t *)"", path ? l : 0);
		qmi_tlv(&q, 2, &tid, 2);
		qrtr_send(QRTR_TYPE_DATA, SERVREG_PORT, h->src_node, h->src_port, q.b, (uint32_t)qmi_finish(&q));
		return;
	}
	if (m.type == QMI_RESPONSE && m.id == SERVREG_SET_ACK)
		return;
	qmi_dump(&m);
}

static void announce(void)
{
	if (qrtr_new_server(PDMAPPER_SERVICE, 1, 1, PDMAPPER_PORT) == 0)
		printf("[%6llu] pd-mapper: serving at %u:%x\n", (unsigned long long)link_ms(), QRTR_NODE_APPS, PDMAPPER_PORT);
	tftp_init();
}

static void rx(const uint8_t *d, uint32_t n)
{
	struct qrtr_hdr h;
	if (n < sizeof(h)) {
		printf("qrtr: short packet %u\n", n);
		return;
	}
	memcpy(&h, d, sizeof(h));
	if (h.version != 1) {
		printf("qrtr: version %u\n", h.version);
		return;
	}
	const uint8_t *p = d + sizeof(h);
	uint32_t len = n - sizeof(h) < h.size ? n - sizeof(h) : h.size;
	if (h.type == QRTR_TYPE_DATA) {
		if (h.confirm_rx)
			qrtr_resume_tx(&h);
		if (h.dst_port == PDMAPPER_PORT)
			pdmapper_handle(&h, p, len);
		else if (h.dst_port == SERVREG_PORT)
			servreg_handle(&h, p, len);
		else if (h.dst_port == TFTP_PORT || (h.dst_port >= TFTP_XFER_PORT0 && h.dst_port < TFTP_XFER_PORT0 + TFTP_XFERS))
			tftp_handle(&h, p, len);
		else
			printf("[%6llu] qrtr: < DATA %u:%x -> %u:%x, %u bytes\n", (unsigned long long)link_ms(), h.src_node,
			       h.src_port, h.dst_node, h.dst_port, len);
		return;
	}
	uint32_t w[5] = { 0 };
	memcpy(w, p, len < sizeof(w) ? len : sizeof(w));
	if (w[0] == QRTR_TYPE_NEW_SERVER) {
		printf("[%6llu] qrtr: DSP server service %#x v%u instance %#x at %u:%x\n", (unsigned long long)link_ms(),
		       w[1], w[2] & 0xff, w[2] >> 8, w[3], w[4]);
		if (w[1] == SERVREG_SERVICE && (w[2] >> 8) == SERVREG_INSTANCE) {
			sreg_node = w[3];
			sreg_port = w[4];
			sreg_known = 1;
		}
		return;
	}
	printf("[%6llu] qrtr: < ctrl type %u (cmd %u) from %u:%x: %x %x %x %x\n", (unsigned long long)link_ms(), h.type,
	       w[0], h.src_node, h.src_port, w[1], w[2], w[3], w[4]);
	if (w[0] == QRTR_TYPE_HELLO) {
		remote_node = h.src_node;
		uint32_t hello[5] = { QRTR_TYPE_HELLO };
		qrtr_send(QRTR_TYPE_HELLO, QRTR_PORT_CTRL, h.src_node, QRTR_PORT_CTRL, hello, sizeof(hello));
		if (!hello_seen) {
			hello_seen = 1;
			announce();
		}
	}
}

int qrtr_adsp_start(void)
{
	return adsp_link_want(CHAN, rx);
}

int qrtr_adsp_up(void)
{
	return hello_seen;
}
