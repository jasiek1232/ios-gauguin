/*
 * APR on the apr_audio_svc GLINK channel: the audio DSP's core (AVCS), AFE,
 * ADM and ASM services, enough for one PCM stream to the speaker port.
 *
 * Packet layouts and the command order follow Xiaomi's gauguin-r-oss
 * audio-kernel (MiCode/vendor_qcom_opensource_audio-kernel 91b2cd73:
 * dsp/q6afe.c, q6adm.c, q6asm.c, asoc/msm-dai-q6-v2.c, asoc/kona.c,
 * include/dsp/apr_audio-v2.h); the values come from the phone's own DT and
 * vendor config:
 *   - speaker = TERT_TDM_RX_0 (vendor mixer_paths_lagoonqrd.xml, both CS35L41 on
 *     it, audio_platform_info_intcodec.xml), AFE port 0x9020, group 0x9120 with
 *     ports 0x9020, 0x9022; DT: clk internal, sync mode 0, sync src 1,
 *     data out 0, invert sync 1, data delay 1, lane mask 0x0001, data align 0
 *   - kona.c: 8 slots of 32 bits (no qcom,tdm-max-slots in the DT), RX_0
 *     channel offsets 0 and 4 (slots 0, 1), bit clock = rate * 32 * 8
 *   - audio buffers go through the audio ion stream (iommus 0x1001, sid mask
 *     0xf): the DSP takes IOVA | (sid & 0xf) << 32
 * Only the "v1" forms (no instance ids) are used, which every AVS takes.
 *
 * Nothing here touches the amps or the TDM pins: without q6_set_amp() (audiod's AUDIOD_SPK) the
 * pins stay GPIOs and no signal leaves the SoC: the DSP plays into its own port.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "adsp_link.h"
#include "dsp_smmu.h"
#include "pmem.h"
#include "q6.h"

#define PACKED __attribute__((packed))

#define APR_HDR_FIELD_CMD	0x0250u	/* SEQ_CMD (2) << 8 | header 5 words << 4 | version 0 (apr.h) */
#define APR_DOMAIN_APPS		5u
#define APR_DOMAIN_ADSP		4u
#define SVC_CORE		3u
#define SVC_AFE			4u
#define SVC_ASM			7u
#define SVC_ADM			8u
#define APR_BASIC_RSP		0x000110e8u

#define AVCS_GET_STATE			0x0001290cu
#define AVCS_GET_STATE_RSP		0x0001290du
#define AVCS_GET_FWK_VERSION		0x0001292cu
#define AVCS_GET_FWK_VERSION_RSP	0x0001292du

#define AFE_PORT_CMD_DEVICE_START	0x000100e5u
#define AFE_PORT_CMD_DEVICE_STOP	0x000100e6u
#define AFE_PORT_CMD_SET_PARAM_V2	0x000100efu
#define AFE_SVC_CMD_SET_PARAM		0x000100f3u
#define AFE_MODULE_AUDIO_DEV_INTERFACE	0x0001020cu
#define AFE_PARAM_ID_TDM_CONFIG		0x0001029du
#define AFE_MODULE_TDM			0x0001028au
#define AFE_PARAM_ID_SLOT_MAPPING	0x00010297u
#define AFE_MODULE_GROUP_DEVICE		0x00010254u
#define AFE_PARAM_ID_GROUP_ENABLE	0x00010256u
#define AFE_PARAM_ID_GROUP_TDM_CONFIG	0x0001029eu
#define AFE_PARAM_ID_TDM_LANE_CONFIG	0x000102c1u
#define AFE_MODULE_CLOCK_SET		0x0001028fu
#define AFE_PARAM_ID_CLOCK_SET		0x00010290u
#define CLK_ID_TER_TDM_IBIT		0x204u
#define CLK_ATTR_INVERT_COUPLE_NO	0x4u

#define ADM_CMD_MATRIX_MAP_ROUTINGS_V5	0x00010325u
#define ADM_CMD_DEVICE_OPEN_V5		0x00010326u
#define ADM_CMD_DEVICE_CLOSE_V5		0x00010327u
#define ADM_CMDRSP_DEVICE_OPEN_V5	0x00010329u
#define ADM_PATH_PLAYBACK		1u
#define DEFAULT_COPP_TOPOLOGY		0x00010314u
#define NULL_COPP_TOPOLOGY		0x00010312u

#define ASM_CMD_SHARED_MEM_MAP_REGIONS		0x00010d92u
#define ASM_CMDRSP_SHARED_MEM_MAP_REGIONS	0x00010d93u
#define ASM_CMD_SHARED_MEM_UNMAP_REGIONS	0x00010d94u
#define ASM_STREAM_CMD_OPEN_WRITE_V3		0x00010db3u
#define ASM_STREAM_CMD_CLOSE			0x00010bcdu
#define ASM_DATA_CMD_MEDIA_FMT_UPDATE_V2	0x00010d98u
#define ASM_DATA_CMD_WRITE_V2			0x00010dabu
#define ASM_DATA_EVENT_WRITE_DONE_V2		0x00010d99u
#define ASM_SESSION_CMD_RUN_V2			0x00010daau
#define ASM_SESSION_CMD_PAUSE			0x00010bd3u
#define ASM_SESSION_EVENT_RX_UNDERFLOW		0x00010c17u
#define ASM_MEDIA_FMT_MULTI_CHANNEL_PCM_V2	0x00010da5u
#define ASM_STREAM_POSTPROCOPO_ID_NONE		0x00010c68u
#define SHMEM8_4K_POOL				3u

#define TDM_PORT	0x9020u
#define TDM_PORT_1	0x9022u
#define TDM_GROUP	0x9120u
#define RATE		48000u
#define CHANNELS	2u
#define BITS		16u
#define SLOTS		8u
#define SLOT_WIDTH	32u
#define AUDIO_SID_BITS	1u		/* audio ion stream 0x1001 & 0xf, in the address's upper word */
#define ASM_SESSION	1u
#define ASM_PORT	((ASM_SESSION << 8) | 1u)	/* session 1, stream 1 */
#define NBUF		8u
#define FRAMES		960u		/* 20 ms */
#define BUF_BYTES	(FRAMES * CHANNELS * BITS / 8)
#define BUF_STRIDE	4096u

struct apr_hdr {
	uint16_t hdr_field, pkt_size;
	uint8_t src_svc, src_domain;
	uint16_t src_port;
	uint8_t dest_svc, dest_domain;
	uint16_t dest_port;
	uint32_t token, opcode;
} PACKED;

static void (*idle_fn)(void);

static void idle(void)
{
	if (idle_fn)
		idle_fn();
	else
		adsp_link_poll(5);
}

/* the reply we wait for (one command at a time); the stream's events are only counted */
static struct {
	uint32_t opcode, len;
	uint8_t d[512];
	int full;
} rsp;
static uint32_t want_cmd, want_op;
static unsigned writes_done, write_errs, underflows;
static uint32_t done_ring[32];
static unsigned done_head, done_tail;

static const char *adsp_err(uint32_t e)
{
	static const char *n[] = { "ok", "EFAILED", "EBADPARAM", "EUNSUPPORTED", "EVERSION", "EUNEXPECTED", "EPANIC",
				   "ENORESOURCE", "EHANDLE", "EALREADY", "ENOTREADY", "EPENDING", "EBUSY", "EABORTED",
				   "EPREEMPTED", "ECONTINUE", "EIMMEDIATE", "ENOTIMPL", "ENEEDMORE", "?", "ENOMEMORY",
				   "ENOTEXIST" };
	return e < sizeof(n) / sizeof(n[0]) ? n[e] : "?";
}

static void apr_rx(const uint8_t *d, uint32_t n)
{
	struct apr_hdr h;
	if (n < sizeof(h)) {
		printf("apr: short packet (%u bytes)\n", n);
		return;
	}
	memcpy(&h, d, sizeof(h));
	uint32_t hl = ((h.hdr_field >> 4) & 0xf) * 4, plen = n > hl ? n - hl : 0;
	const uint8_t *p = d + hl;
	uint32_t w[4] = { 0 };
	memcpy(w, p, plen < sizeof(w) ? plen : sizeof(w));
	if (h.opcode == ASM_DATA_EVENT_WRITE_DONE_V2) {
		writes_done++;
		if (plen >= 16 && w[3]) {
			if (write_errs++ < 3)
				printf("[%6llu] asm: write done with status %u (%s)\n", (unsigned long long)adsp_link_ms(),
				       w[3], adsp_err(w[3]));
		}
		if (done_head - done_tail < 32)
			done_ring[done_head++ % 32] = w[0];
		return;
	}
	if (h.opcode == ASM_SESSION_EVENT_RX_UNDERFLOW) {
		if (underflows++ < 3)
			printf("[%6llu] asm: underflow\n", (unsigned long long)adsp_link_ms());
		return;
	}
	printf("[%6llu] apr: < %08x from svc %u port %#x token %#x, %u bytes", (unsigned long long)adsp_link_ms(),
	       h.opcode, h.src_svc, h.src_port, h.token, plen);
	if (h.opcode == APR_BASIC_RSP && plen >= 8)
		printf(": %08x -> %u (%s)", w[0], w[1], adsp_err(w[1]));
	printf("\n");
	if (want_cmd && (h.opcode == want_op || (h.opcode == APR_BASIC_RSP && plen >= 8 && w[0] == want_cmd))) {
		rsp.opcode = h.opcode;
		rsp.len = plen < sizeof(rsp.d) ? plen : sizeof(rsp.d);
		memcpy(rsp.d, p, rsp.len);
		rsp.full = 1;
	}
}

static int apr_send(uint8_t svc, uint16_t port, uint32_t opcode, uint32_t token, const void *payload, uint32_t len)
{
	uint8_t b[512];
	struct apr_hdr h = {
		.hdr_field = APR_HDR_FIELD_CMD, .pkt_size = (uint16_t)(sizeof(h) + len), .src_svc = svc,
		.src_domain = APR_DOMAIN_APPS, .src_port = port, .dest_svc = svc, .dest_domain = APR_DOMAIN_ADSP,
		.dest_port = port, .token = token, .opcode = opcode,
	};
	if (sizeof(h) + len > sizeof(b))
		return -1;
	memcpy(b, &h, sizeof(h));
	if (len)
		memcpy(b + sizeof(h), payload, len);
	return adsp_link_send(APR_CHAN, b, (uint32_t)(sizeof(h) + len));
}

/*
 * Send a command and wait for its answer: the basic result (returns its status,
 * 0 = ok) or the reply opcode rop (returns 0, payload in rsp). -1: no answer.
 */
static int q6_cmd(uint8_t svc, uint16_t port, uint32_t opcode, const void *p, uint32_t len, uint32_t rop, unsigned ms,
		  const char *what)
{
	static uint32_t token = 0x100;
	rsp.full = 0;
	want_cmd = opcode;
	want_op = rop ? rop : 0xffffffffu;
	if (apr_send(svc, port, opcode, token++, p, len)) {
		printf("q6: %s: send failed\n", what);
		want_cmd = 0;
		return -1;
	}
	uint64_t end = adsp_link_ms() + ms;
	while (!rsp.full && adsp_link_ms() < end)
		idle();
	want_cmd = 0;
	if (!rsp.full) {
		printf("q6: %s: no answer in %u ms\n", what, ms);
		return -1;
	}
	if (rsp.opcode == APR_BASIC_RSP) {
		uint32_t st;
		memcpy(&st, rsp.d + 4, 4);
		printf("q6: %s: %s\n", what, st ? adsp_err(st) : "ok");
		return (int)st;
	}
	return 0;
}

void q6_start(void (*fn)(void))
{
	idle_fn = fn;
	adsp_link_want(APR_CHAN, apr_rx);
}

int q6_open(void)
{
	return adsp_link_is_open(APR_CHAN);
}

int q6_core_ready(unsigned tries)
{
	for (unsigned t = 0; t < tries; t++) {
		if (q6_cmd(SVC_CORE, 0, AVCS_GET_STATE, NULL, 0, AVCS_GET_STATE_RSP, 500, "core state") == 0 &&
		    rsp.opcode == AVCS_GET_STATE_RSP && rsp.len >= 4) {
			uint32_t v;
			memcpy(&v, rsp.d, 4);
			printf("[%6llu] apr: audio core state %u%s\n", (unsigned long long)adsp_link_ms(), v,
			       v == 1 ? " (ready)" : "");
			if (v == 1)
				return 1;
		}
		uint64_t end = adsp_link_ms() + 500;
		while (adsp_link_ms() < end)
			idle();
	}
	return 0;
}

void q6_versions(void)
{
	if (q6_cmd(SVC_CORE, 0, AVCS_GET_FWK_VERSION, NULL, 0, AVCS_GET_FWK_VERSION_RSP, 1000, "versions") ||
	    rsp.opcode != AVCS_GET_FWK_VERSION_RSP || rsp.len < 20)
		return;
	uint32_t v[5];
	memcpy(v, rsp.d, 20);
	printf("apr: AVS %u.%u.%u.%u, %u services:", v[0], v[1], v[2], v[3], v[4]);
	for (uint32_t i = 0; i < v[4] && 20 + 12 * i + 12 <= rsp.len; i++) {
		uint32_t s[3];
		memcpy(s, rsp.d + 20 + 12 * i, 12);
		printf(" %#x v%u.%u", s[0], s[1], s[2]);
	}
	printf("\n");
}

/* ---- AFE: set-param in band (param_hdr_v1), on a port or on the service ---- */

static int afe_port_param(uint16_t port, uint32_t module, uint32_t param, const void *data, uint16_t size,
			  const char *what)
{
	struct {
		uint16_t port_id, payload_size;
		uint32_t addr_lsw, addr_msw, mem_map_handle;
		uint32_t module_id, param_id;
		uint16_t param_size, reserved;
	} PACKED h = { port, (uint16_t)(12 + size), 0, 0, 0, module, param, size, 0 };
	uint8_t b[256];
	if (sizeof(h) + size > sizeof(b))
		return -1;
	memcpy(b, &h, sizeof(h));
	memcpy(b + sizeof(h), data, size);
	return q6_cmd(SVC_AFE, 0, AFE_PORT_CMD_SET_PARAM_V2, b, (uint32_t)(sizeof(h) + size), 0, 1000, what);
}

static int afe_svc_param(uint32_t module, uint32_t param, const void *data, uint16_t size, const char *what)
{
	struct {
		uint32_t payload_size;
		uint32_t addr_lsw, addr_msw, mem_map_handle;
		uint32_t module_id, param_id;
		uint16_t param_size, reserved;
	} PACKED h = { 12u + size, 0, 0, 0, module, param, size, 0 };
	uint8_t b[256];
	if (sizeof(h) + size > sizeof(b))
		return -1;
	memcpy(b, &h, sizeof(h));
	memcpy(b + sizeof(h), data, size);
	return q6_cmd(SVC_AFE, 0, AFE_SVC_CMD_SET_PARAM, b, (uint32_t)(sizeof(h) + size), 0, 1000, what);
}

static int afe_clock(int on)
{
	struct {
		uint32_t minor, clk_id, freq;
		uint16_t attri, root;
		uint32_t enable;
	} PACKED c = { 1, CLK_ID_TER_TDM_IBIT, RATE * SLOT_WIDTH * SLOTS, CLK_ATTR_INVERT_COUPLE_NO, 0, on ? 1u : 0u };
	return afe_svc_param(AFE_MODULE_CLOCK_SET, AFE_PARAM_ID_CLOCK_SET, &c, sizeof(c),
			     on ? "afe: TERT TDM bit clock on" : "afe: TERT TDM bit clock off");
}

static int afe_group(int on)
{
	struct {
		uint16_t group_id, enable;
	} PACKED e = { TDM_GROUP, on ? 1 : 0 };
	if (on) {
		struct {
			uint32_t minor;
			uint16_t group_id, reserved;
			uint16_t port_id[8];
			uint32_t num_channels, sample_rate, bit_width;
			uint16_t nslots_per_frame, slot_width;
			uint32_t slot_mask;
		} PACKED g = { 1, TDM_GROUP, 0,
			       { TDM_PORT, TDM_PORT_1, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff },
			       SLOTS /* x 1 lane */, RATE, SLOT_WIDTH, SLOTS, SLOT_WIDTH, (1u << SLOTS) - 1 };
		struct {
			uint16_t port_id, lane_mask;
		} PACKED l = { TDM_GROUP, 0x0001 };
		if (afe_svc_param(AFE_MODULE_GROUP_DEVICE, AFE_PARAM_ID_GROUP_TDM_CONFIG, &g, sizeof(g),
				  "afe: TERT TDM RX group config"))
			return -1;
		afe_svc_param(AFE_MODULE_GROUP_DEVICE, AFE_PARAM_ID_TDM_LANE_CONFIG, &l, sizeof(l),
			      "afe: TERT TDM RX lane mask");	/* not every AVS has it */
	}
	return afe_svc_param(AFE_MODULE_GROUP_DEVICE, AFE_PARAM_ID_GROUP_ENABLE, &e, sizeof(e),
			     on ? "afe: TERT TDM RX group enable" : "afe: TERT TDM RX group disable");
}

static int afe_port_start(void)
{
	struct {
		uint32_t minor, num_channels, sample_rate, bit_width;
		uint16_t data_format, sync_mode, sync_src, nslots_per_frame;
		uint16_t data_out, invert_sync, sync_data_delay, slot_width;
		uint32_t slot_mask;
	} PACKED t = { 1, CHANNELS, RATE, BITS, 0 /* linear PCM */, 0, 1, SLOTS, 0, 1, 1, SLOT_WIDTH, 0x3 };
	struct {
		uint32_t minor;
		uint16_t num_channel, bitwidth;
		uint32_t data_align;
		uint16_t offset[8];
	} PACKED m = { 1, CHANNELS, BITS, 0, { 0, 4, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff } };
	struct {
		uint16_t port_id, reserved;
	} PACKED s = { TDM_PORT, 0 };
	if (afe_port_param(TDM_PORT, AFE_MODULE_AUDIO_DEV_INTERFACE, AFE_PARAM_ID_TDM_CONFIG, &t, sizeof(t),
			   "afe: TERT_TDM_RX_0 config"))
		return -1;
	if (afe_port_param(TDM_PORT, AFE_MODULE_TDM, AFE_PARAM_ID_SLOT_MAPPING, &m, sizeof(m),
			   "afe: TERT_TDM_RX_0 slot mapping"))
		return -1;
	return q6_cmd(SVC_AFE, 0, AFE_PORT_CMD_DEVICE_START, &s, sizeof(s), 0, 1000, "afe: TERT_TDM_RX_0 start");
}

static int afe_port_stop(void)
{
	struct {
		uint16_t port_id, reserved;
	} PACKED s = { TDM_PORT, 0 };
	return q6_cmd(SVC_AFE, 0, AFE_PORT_CMD_DEVICE_STOP, &s, sizeof(s), 0, 1000, "afe: TERT_TDM_RX_0 stop");
}

/* ---- ADM: a COPP on the port, the stream routed to it ---- */

static int adm_open(uint32_t topology, uint16_t *copp)
{
	struct {
		uint16_t flags, mode, endpoint_1, endpoint_2;
		uint32_t topology_id;
		uint16_t num_channels, bit_width;
		uint32_t sample_rate;
		uint8_t map[8];
	} PACKED o = { 0, ADM_PATH_PLAYBACK, TDM_PORT, 0xffff, topology, CHANNELS, BITS, RATE, { 1, 2 } };
	char what[64];
	snprintf(what, sizeof(what), "adm: open COPP (topology %#x)", topology);
	int r = q6_cmd(SVC_ADM, TDM_PORT, ADM_CMD_DEVICE_OPEN_V5, &o, sizeof(o), ADM_CMDRSP_DEVICE_OPEN_V5, 2000, what);
	if (r)
		return r;
	uint32_t st;
	memcpy(&st, rsp.d, 4);
	memcpy(copp, rsp.d + 4, 2);
	printf("q6: %s: %s, COPP %u\n", what, st ? adsp_err(st) : "ok", *copp);
	return (int)st;
}

static int adm_route(uint16_t copp)
{
	struct {
		uint32_t matrix_id, num_sessions;
		uint16_t session_id, num_copps;
		uint16_t copp_id, pad;
	} PACKED m = { 0 /* audio RX */, 1, ASM_SESSION, 1, copp, 0 };
	return q6_cmd(SVC_ADM, 0, ADM_CMD_MATRIX_MAP_ROUTINGS_V5, &m, sizeof(m), 0, 1000, "adm: route session 1 to the COPP");
}

/* ---- ASM: shared memory, a PCM stream, writes ---- */

static int asm_map(uint32_t iova, uint32_t size, uint32_t *handle)
{
	struct {
		uint16_t pool, num_regions;
		uint32_t property;
		uint32_t lsw, msw, size;
	} PACKED m = { SHMEM8_4K_POOL, 1, 0, iova, AUDIO_SID_BITS, size };
	int r = q6_cmd(SVC_ASM, 0, ASM_CMD_SHARED_MEM_MAP_REGIONS, &m, sizeof(m), ASM_CMDRSP_SHARED_MEM_MAP_REGIONS, 1000,
		       "asm: map buffers");
	if (r || rsp.opcode != ASM_CMDRSP_SHARED_MEM_MAP_REGIONS || rsp.len < 4)
		return r ? r : -1;
	memcpy(handle, rsp.d, 4);
	printf("q6: asm: map buffers: handle %#x\n", *handle);
	return 0;
}

static int asm_open(void)
{
	struct {
		uint32_t mode_flags;
		uint16_t sink, bits;
		uint32_t postproc, fmt;
	} PACKED o = { 0, 0 /* device matrix */, BITS, ASM_STREAM_POSTPROCOPO_ID_NONE, ASM_MEDIA_FMT_MULTI_CHANNEL_PCM_V2 };
	if (q6_cmd(SVC_ASM, ASM_PORT, ASM_STREAM_CMD_OPEN_WRITE_V3, &o, sizeof(o), 0, 1000, "asm: open PCM playback"))
		return -1;
	return 0;
}

static int asm_format(void)
{
	struct {
		uint32_t blk_size;
		uint16_t num_channels, bits;
		uint32_t rate;
		uint16_t is_signed, reserved;
		uint8_t map[8];
	} PACKED f = { 20, CHANNELS, BITS, RATE, 1, 0, { 1, 2 } };
	return q6_cmd(SVC_ASM, ASM_PORT, ASM_DATA_CMD_MEDIA_FMT_UPDATE_V2, &f, sizeof(f), 0, 1000,
		      "asm: media format 48 kHz 16-bit stereo");
}

static int asm_write(uint32_t iova, uint32_t handle, uint32_t seq)
{
	struct {
		uint32_t lsw, msw, handle, size, seq, ts_lsw, ts_msw, flags;
	} PACKED w = { iova, AUDIO_SID_BITS, handle, BUF_BYTES, seq, 0, 0, 0 };
	return apr_send(SVC_ASM, ASM_PORT, ASM_DATA_CMD_WRITE_V2, seq, &w, sizeof(w));
}

/* what is set up, so q6_teardown can undo it */
static struct {
	int clock, group, port, copp_open, mapped, stream, running, amp_prep, amp_on;
	uint16_t copp;
	uint32_t handle;
} st;

static const struct q6_amp *amp;

void q6_set_amp(const struct q6_amp *a)
{
	amp = a;
}

void q6_teardown(void)
{
	if (st.amp_on) {
		amp->stop();
		st.amp_on = 0;
	}
	if (st.running) {
		q6_cmd(SVC_ASM, ASM_PORT, ASM_SESSION_CMD_PAUSE, NULL, 0, 0, 500, "asm: pause");
		st.running = 0;
	}
	if (st.stream) {
		q6_cmd(SVC_ASM, ASM_PORT, ASM_STREAM_CMD_CLOSE, NULL, 0, 0, 1000, "asm: close");
		st.stream = 0;
	}
	if (st.copp_open) {
		q6_cmd(SVC_ADM, st.copp, ADM_CMD_DEVICE_CLOSE_V5, NULL, 0, 0, 1000, "adm: close COPP");
		st.copp_open = 0;
	}
	if (st.mapped) {
		q6_cmd(SVC_ASM, 0, ASM_CMD_SHARED_MEM_UNMAP_REGIONS, &st.handle, 4, 0, 1000, "asm: unmap buffers");
		st.mapped = 0;
	}
	if (st.port) {
		afe_port_stop();
		st.port = 0;
	}
	if (st.group) {
		afe_group(0);
		st.group = 0;
	}
	if (st.clock) {
		afe_clock(0);
		st.clock = 0;
	}
	if (st.amp_prep) {
		amp->release();
		st.amp_prep = 0;
	}
}

static uint32_t core_state(void)
{
	uint32_t v = 0xffffffffu;
	if (q6_cmd(SVC_CORE, 0, AVCS_GET_STATE, NULL, 0, AVCS_GET_STATE_RSP, 500, "core state") == 0 &&
	    rsp.opcode == AVCS_GET_STATE_RSP && rsp.len >= 4)
		memcpy(&v, rsp.d, 4);
	return v;
}

/*
 * Wait for the AFE (in the audio PD, which takes a while to load after it is created): a harmless
 * command (stop on the idle speaker port) until it answers, the core's state logged as it changes.
 */
static int q6_wait_afe(unsigned ms)
{
	struct {
		uint16_t port_id, reserved;
	} PACKED s = { TDM_PORT, 0 };
	uint32_t last = 0xfffffffeu;
	uint64_t end = adsp_link_ms() + ms;
	adsp_link_list();
	while (adsp_link_ms() < end) {
		uint32_t v = core_state();
		if (v != last)
			printf("[%6llu] q6: audio core state %#x\n", (unsigned long long)adsp_link_ms(), v);
		last = v;
		if (q6_cmd(SVC_AFE, 0, AFE_PORT_CMD_DEVICE_STOP, &s, sizeof(s), 0, 1000, "probe: afe stop TERT_TDM_RX_0") >= 0) {
			printf("[%6llu] q6: the AFE answers\n", (unsigned long long)adsp_link_ms());
			return 0;
		}
		uint64_t e = adsp_link_ms() + 500;
		while (adsp_link_ms() < e)
			idle();
	}
	adsp_link_list();
	return -1;
}

static int16_t tone_pcm[FRAMES * CHANNELS];

static unsigned tone_fill(int16_t *pcm, unsigned frames)
{
	memcpy(pcm, tone_pcm, frames * CHANNELS * sizeof(int16_t));
	return frames;
}

static int tone_more(void)
{
	return 1;
}

int q6_tone(unsigned secs, unsigned hz, int dbfs)
{
	printf("[%6llu] q6: tone %u Hz at %d dBFS for %u s on TERT_TDM_RX_0 (48 kHz, 16-bit, 2 of 8 x 32-bit slots)\n",
	       (unsigned long long)adsp_link_ms(), hz, dbfs, secs);
	/* each 20 ms buffer a whole number of periods when hz divides 50 */
	double level = 32767.0 * pow(10.0, dbfs / 20.0);
	for (unsigned i = 0; i < FRAMES; i++) {
		int16_t v = (int16_t)lrint(level * sin(2.0 * M_PI * hz * i / RATE));
		tone_pcm[2 * i] = tone_pcm[2 * i + 1] = v;
	}
	static const struct q6_src src = { tone_fill, tone_more };
	return q6_play(secs, &src);
}

int q6_play(unsigned secs, const struct q6_src *src)
{
	/* the buffers: NBUF x 20 ms, allocated once (the DMA pool is not given back) */
	static uint64_t pa;
	static uint32_t iova;
	if (!iova)
		iova = dsp_dma_alloc(NBUF * BUF_STRIDE, &pa);
	if (!iova) {
		printf("q6: no DMA memory\n");
		return -1;
	}
	static int16_t pcm[FRAMES * CHANNELS];
	unsigned long real = 0, total = 0;
	for (unsigned b = 0; b < NBUF; b++) {
		real += src->fill(pcm, FRAMES);
		total += FRAMES;
		pm_wr(pa + b * BUF_STRIDE, pcm, sizeof(pcm));
	}

	int rc = -1;
	if (q6_wait_afe(40000)) {
		printf("q6: the AFE does not answer in 40 s\n");
		goto out;
	}
	if (amp) {
		st.amp_prep = 1;	/* released even if prepare fails half-way */
		if (amp->prepare())
			goto out;
	}
	if (afe_clock(1))
		goto out;
	st.clock = 1;
	if (afe_group(1))
		goto out;
	st.group = 1;
	if (afe_port_start())
		goto out;
	st.port = 1;
	if (amp) {
		st.amp_on = 1;		/* turned off even if start fails half-way */
		if (amp->start())
			goto out;
	}
	if (adm_open(DEFAULT_COPP_TOPOLOGY, &st.copp) && adm_open(NULL_COPP_TOPOLOGY, &st.copp))
		goto out;
	st.copp_open = 1;
	if (asm_map(iova, NBUF * BUF_STRIDE, &st.handle))
		goto out;
	st.mapped = 1;
	if (asm_open())
		goto out;
	st.stream = 1;
	if (adm_route(st.copp))
		goto out;
	if (asm_format())
		goto out;
	writes_done = write_errs = underflows = 0;
	done_head = done_tail = 0;
	uint32_t seq = 0;
	for (unsigned b = 0; b < NBUF; b++)
		asm_write(iova + b * BUF_STRIDE, st.handle, seq++);
	struct {
		uint32_t flags, lsw, msw;
	} PACKED run = { 0, 0, 0 };	/* start now */
	if (q6_cmd(SVC_ASM, ASM_PORT, ASM_SESSION_CMD_RUN_V2, &run, sizeof(run), 0, 1000, "asm: run"))
		goto out;
	st.running = 1;
	uint64_t t0 = adsp_link_ms(), end = t0 + secs * 1000ull, next = t0 + 1000, chk = t0 + 100;
	unsigned last = 0;
	int amp_fault = 0;
	while ((!secs || adsp_link_ms() < end) && src->more()) {
		idle();
		if (amp && adsp_link_ms() >= chk) {
			chk += 100;
			if (amp->check()) {
				amp_fault = 1;
				printf("[%6llu] q6: the amp reports an error: stopping\n", (unsigned long long)adsp_link_ms());
				break;
			}
		}
		while (done_tail != done_head) {
			uint32_t a = done_ring[done_tail++ % 32];
			if (a >= iova && a < iova + NBUF * BUF_STRIDE) {
				real += src->fill(pcm, FRAMES);
				total += FRAMES;
				pm_wr(pa + (a - iova), pcm, sizeof(pcm));
				asm_write(a, st.handle, seq++);
			}
		}
		if (secs && adsp_link_ms() >= next) {
			printf("[%6llu] q6: %u buffers played (%u in the last second), %u underflows\n",
			       (unsigned long long)adsp_link_ms(), writes_done, writes_done - last, underflows);
			last = writes_done;
			next += 1000;
		}
	}
	uint64_t ms = adsp_link_ms() - t0;
	printf("[%6llu] q6: played %u buffers of 20 ms in %llu ms (%.1f/s, real time is 50/s), %u write errors, "
	       "%u underflows; %lu of %lu frames from the source\n",
	       (unsigned long long)adsp_link_ms(), writes_done, (unsigned long long)ms,
	       ms ? writes_done * 1000.0 / (double)ms : 0.0, write_errs, underflows, real, total);
	rc = writes_done > 0 && !write_errs && !amp_fault ? 0 : -1;
out:
	if (rc)
		adsp_link_list();
	q6_teardown();
	/* let the last write-dones drain before the buffers can go */
	uint64_t e = adsp_link_ms() + 200;
	while (adsp_link_ms() < e)
		idle();
	return rc;
}
