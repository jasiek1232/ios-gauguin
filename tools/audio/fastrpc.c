/*
 * fastrpc with the audio DSP, without a kernel driver: invokes go over the
 * GLINK channel "fastrpcglink-apps-dsp", their argument buffers through the
 * apps SMMU (dsp_smmu.c). Written for audiod from the protocol as these
 * describe it (no code taken from them):
 *  - Xiaomi kernel drivers/char/adsprpc.c (lagoon): message {pid, tid, ctx,
 *    handle, sc, addr, size}; buffer = remote args {pv, len}, invoke list
 *    {num, pgidx}, pages {addr, size}, 16 fd and 64 crc words, an early-wake
 *    word, then each argument 128-byte aligned; the session's bank number
 *    (SID & 0xf) in address bits 32+; ctx = id << 4 | pd; INIT_ATTACH for
 *    the sensors PD: handle 1, method 0, the tgid, pd 2, from the kernel
 *    (pid 0).
 *  - Qualcomm's IDLs (github.com/quic/fastrpc idl/, BSD-3): adsp_listener
 *    (handle 3: init2 = 3, next2 = 4), adsp_default_listener.register,
 *    apps_remotectl, apps_std, apps_mem, adspmsgd_apps; and how interfaces
 *    marshal: scalar inputs packed in the first in-buffer (with each in or
 *    out sequence's length), scalar outputs in the first out-buffer, each
 *    sequence a buffer of its own; method ids above 30 go as 31 with the id
 *    in the first input word.
 *  - linux-msm/hexagonrpc (used as a reference only): the sensors PD needs a
 *    process attached (INIT_ATTACH_SNS) whose listener serves its reverse
 *    calls (file reads of the sensor registry and config); next2 carries a
 *    reverse call's input buffers as {u32 length, pad to 8, data}... and
 *    takes the answers back the same way.
 *
 * Reverse calls are served from FRPC_ROOT, which holds copies: nothing the
 * DSP writes reaches the phone's own partitions.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "adsp_link.h"
#include "dsp_smmu.h"
#include "fastrpc.h"
#include "pmem.h"

#define CHAN		"fastrpcglink-apps-dsp"
#define FRPC_ROOT	"/var/local/fw/adsp-fs"
#define SESSION_CB	3u		/* compute bank 10: SID 0x1003 */
#define NSLOT		4
#define SLOT_SIZE	(512u << 10)
#define INBUF_CAP	(160u << 10)	/* a reverse call's inputs, as next2 returns them */
#define OUT_CAP		(160u << 10)	/* our answers to it */
#define BALIGN		128u

#define SC(m, in, out)	(((uint32_t)(m) << 24) | ((uint32_t)(in) << 16) | ((uint32_t)(out) << 8))
#define SC_METHOD(sc)	(((sc) >> 24) & 0x1f)
#define SC_IN(sc)	(((sc) >> 16) & 0xff)
#define SC_OUT(sc)	(((sc) >> 8) & 0xff)
#define SC_HANDLES(sc)	((((sc) >> 4) & 0xf) + ((sc) & 0xf))

#define AEE_EFAILED	1
#define AEE_ENOMEMORY	2
#define AEE_EUNABLETOLOAD 6
#define AEE_EBADPARM	14
#define AEE_EUNSUPPORTED 20

struct frpc_msg {
	uint32_t pid, tid;
	uint64_t ctx;
	uint32_t handle, sc;
	uint64_t addr, size;
};
struct frpc_rsp {
	uint64_t ctx;
	int32_t retval;
	uint32_t flags, early_wake, version;
};
struct frpc_buf {
	void *p;
	uint32_t len;
};

static struct slot {
	int busy, done;
	int32_t retval;
	uint32_t iova, nin, nout, used, pos[32];
	uint64_t pa;
	struct frpc_buf b[32];
} slot[NSLOT];
static uint8_t shadow[SLOT_SIZE];
static int started;

/* ---- invokes ---- */

static void rx(const uint8_t *d, uint32_t n)
{
	struct frpc_rsp r = { 0 };
	if (n < 12) {
		printf("fastrpc: short message %u\n", n);
		return;
	}
	memcpy(&r, d, n < sizeof(r) ? n : sizeof(r));
	if (n >= 24 && (r.flags == 1 || r.flags == 2))
		return;		/* early-wake hints; the real answer follows */
	unsigned i = (unsigned)((r.ctx & 0xff0) >> 4);
	if (i < 1 || i > NSLOT || !slot[i - 1].busy) {
		printf("fastrpc: answer for unknown ctx %#llx (%d)\n", (unsigned long long)r.ctx, r.retval);
		return;
	}
	slot[i - 1].retval = r.retval;
	slot[i - 1].done = 1;
}

/* b[0..nin) inputs, b[nin..nin+nout) outputs; pd 0 root, 2 sensors */
static int invoke_start(int kernel, uint32_t tgid, uint32_t pd, uint32_t handle, uint32_t sc, const struct frpc_buf *b)
{
	int s;
	for (s = 0; s < NSLOT && slot[s].busy; s++)
		;
	if (s == NSLOT) {
		printf("fastrpc: no free slot\n");
		return -1;
	}
	struct slot *t = &slot[s];
	uint32_t nin = SC_IN(sc), nout = SC_OUT(sc), n = nin + nout;
	if (SC_HANDLES(sc) || n > 32)
		return -1;
	uint32_t meta = 40 * n + 8 * 16 + 4 * 64 + 4, off = (meta + BALIGN - 1) & ~(BALIGN - 1);
	for (uint32_t i = 0; i < n; i++) {
		off = (off + BALIGN - 1) & ~(BALIGN - 1);
		t->pos[i] = off;
		off += b[i].len;
	}
	if (off > SLOT_SIZE) {
		printf("fastrpc: %u bytes of arguments do not fit\n", off);
		return -1;
	}
	memset(shadow, 0, off);
	uint64_t hi = (uint64_t)SESSION_CB << 32;
	for (uint32_t i = 0; i < n; i++) {
		uint64_t pv = t->iova + t->pos[i], len = b[i].len;
		uint32_t list[2] = { len ? 1u : 0u, i };
		uint64_t first = pv & ~4095ull, last = (pv + (len ? len : 1) - 1) & ~4095ull;
		uint64_t page[2] = { first | hi, last - first + 4096 };
		memcpy(shadow + 16 * i, &pv, 8);
		memcpy(shadow + 16 * i + 8, &len, 8);
		memcpy(shadow + 16 * n + 8 * i, list, 8);
		memcpy(shadow + 24 * n + 16 * i, page, 16);
		if (i < nin && len)
			memcpy(shadow + t->pos[i], b[i].p, len);
	}
	pm_wr(t->pa, shadow, (off + 3) & ~3u);
	t->nin = nin;
	t->nout = nout;
	t->used = off;
	memcpy(t->b, b, n * sizeof(*b));
	t->busy = 1;
	t->done = 0;
	struct frpc_msg m = {
		.pid = kernel ? 0 : tgid, .tid = tgid, .ctx = ((uint64_t)(s + 1) << 4) | pd, .handle = handle, .sc = sc,
		.addr = t->iova | hi, .size = (off + 4095) & ~4095u,
	};
	if (adsp_link_send(CHAN, &m, sizeof(m))) {
		t->busy = 0;
		return -1;
	}
	return s;
}

static int32_t invoke_finish(int s)
{
	struct slot *t = &slot[s];
	if (t->nout) {
		uint32_t from = t->pos[t->nin] & ~3u;
		pm_rd(t->pa + from, shadow + from, (t->used - from + 3) & ~3u);
		for (uint32_t i = t->nin; i < t->nin + t->nout; i++)
			if (t->b[i].len)
				memcpy(t->b[i].p, shadow + t->pos[i], t->b[i].len);
	}
	t->busy = 0;
	return t->retval;
}

static int32_t invoke(int kernel, uint32_t tgid, uint32_t pd, uint32_t handle, uint32_t sc, const struct frpc_buf *b,
		      unsigned ms)
{
	int s = invoke_start(kernel, tgid, pd, handle, sc, b);
	if (s < 0)
		return -1;
	uint64_t end = adsp_link_ms() + ms;
	while (!slot[s].done && adsp_link_ms() < end)
		adsp_link_poll(2);
	if (!slot[s].done) {
		printf("fastrpc: handle %u sc %08x: no answer in %u ms\n", handle, sc, ms);
		return -1;	/* the slot stays busy: the DSP may still write into it */
	}
	return invoke_finish(s);
}

/* ---- processes on the DSP and their listeners ---- */

static struct proc {
	const char *name;
	uint32_t pd, tgid;
	int state;		/* 0 off, 1 waiting in next2, 2 dead */
	int slot;
	uint32_t prim_in[4], prim_out[4], ret_len;
	uint8_t *inbufs, *ret;
	unsigned calls;
} procs[3];	/* sensors (pd 2), audio (pd 1), root (pd 0) */

static struct proc *proc_for(const char *name, uint32_t pd)
{
	struct proc *p = &procs[pd == 2 ? 0 : pd == 1 ? 1 : 2];
	if (p->state)
		return NULL;
	p->name = name;
	p->pd = pd;
	p->tgid = (uint32_t)getpid() * 4 + pd;
	if (!p->inbufs)
		p->inbufs = malloc(INBUF_CAP);
	if (!p->ret)
		p->ret = malloc(OUT_CAP);
	return p->inbufs && p->ret ? p : NULL;
}

static int next2(struct proc *p, uint32_t rctx, uint32_t result)
{
	p->prim_in[0] = rctx;
	p->prim_in[1] = result;
	p->prim_in[2] = p->ret_len;
	p->prim_in[3] = INBUF_CAP;
	struct frpc_buf b[4] = {
		{ p->prim_in, 16 }, { p->ret, p->ret_len }, { p->prim_out, 16 }, { p->inbufs, INBUF_CAP },
	};
	p->slot = invoke_start(0, p->tgid, p->pd, 3, SC(4, 2, 2), b);
	p->state = p->slot < 0 ? 2 : 1;
	return p->slot < 0 ? -1 : 0;
}

/* a reverse call, decoded */
struct rq {
	struct proc *p;
	uint32_t handle, sc, method, nin, nout;
	const uint8_t *in[32];
	uint32_t inlen[32];
	const uint8_t *prim;	/* in[0], past an extended method id */
	uint32_t primlen;
	uint8_t *out[32];
	uint32_t outlen[32];
};
static uint8_t oarea[OUT_CAP];
static uint32_t ouse;

static uint8_t *oput(struct rq *r, uint32_t i, uint32_t len)
{
	if (i >= r->nout || ouse + len > sizeof(oarea))
		return NULL;
	r->out[i] = oarea + ouse;
	r->outlen[i] = len;
	memset(r->out[i], 0, len);
	ouse += (len + 7) & ~7u;
	return r->out[i];
}

static uint32_t u32at(const struct rq *r, uint32_t off)
{
	uint32_t v = 0;
	if (off + 4 <= r->primlen)
		memcpy(&v, r->prim + off, 4);
	return v;
}

static const char *str_in(const struct rq *r, uint32_t i)
{
	if (i >= r->nin || !r->inlen[i] || r->in[i][r->inlen[i] - 1] != 0)
		return NULL;
	return (const char *)r->in[i];
}

/* ---- apps_std on FRPC_ROOT ---- */

static int fds[64];
static DIR *dirs[16];

/* "." and ".." resolved by name (it asks for registry/registry/../temp.json); -1 if it climbs out */
static int normalize(const char *in, char *out, size_t n)
{
	char tmp[320];
	size_t len = 0;
	if (strlen(in) >= sizeof(tmp))
		return -1;
	strcpy(tmp, in);
	out[0] = 0;
	for (char *save = NULL, *c = strtok_r(tmp, "/", &save); c; c = strtok_r(NULL, "/", &save)) {
		if (!strcmp(c, "."))
			continue;
		if (!strcmp(c, "..")) {
			if (!len)
				return -1;
			while (len && out[len - 1] != '/')
				len--;
			if (len)
				len--;
			out[len] = 0;
			continue;
		}
		if (len + 1 + strlen(c) + 1 > n)
			return -1;
		out[len++] = '/';
		strcpy(out + len, c);
		len += strlen(c);
	}
	if (!len)
		strcpy(out, "/");
	return 0;
}

/* DSP path -> ours; 0 = ok */
static int map_path(const char *dsp_in, char *out, size_t n)
{
	char dsp[320];
	if (normalize(dsp_in, dsp, sizeof(dsp)))
		return -1;
	static const struct { const char *from, *to; } alias[] = {
		{ "/mnt/vendor/persist/", "/persist/" },
		{ "/system/vendor/", "/vendor/" },
		{ "/sns/", "/persist/" },
	};
	for (unsigned i = 0; i < sizeof(alias) / sizeof(alias[0]); i++)
		if (!strncmp(dsp, alias[i].from, strlen(alias[i].from))) {
			snprintf(out, n, FRPC_ROOT "%s%s", alias[i].to, dsp + strlen(alias[i].from));
			return 0;
		}
	snprintf(out, n, FRPC_ROOT "%s%s", dsp[0] == '/' ? "" : "/", dsp);
	return 0;
}

static int writable(const char *ours)
{
	return !strncmp(ours, FRPC_ROOT "/persist/", strlen(FRPC_ROOT "/persist/"));
}

static int open_mode(const char *mode)
{
	int plus = strchr(mode, '+') != NULL;
	if (mode[0] == 'w')
		return (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_TRUNC;
	if (mode[0] == 'a')
		return (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_APPEND;
	return plus ? O_RDWR : O_RDONLY;
}

/* opens name (absolute, or in the search list for env); errno-style result, *fh on success */
static int32_t std_open(const char *env, const char *name, const char *mode, uint32_t *fh)
{
	static const char *libs[] = { "/vendor/lib/rfsa/adsp", "/vendor/dsp/adsp", "/vendor/dsp", "/usr/lib/qcom/adsp",
				      "/dsp", NULL };
	static const char *avs[] = { "/vendor/etc/acdbdata", NULL };
	const char **dirs_ = env && !strcmp(env, "ADSP_AVS_CFG_PATH") ? avs : libs;
	char cand[8][320];
	int nc = 0, flags = open_mode(mode), fd = -1, err = ENOENT;
	if (name[0] == '/') {
		if (map_path(name, cand[nc], sizeof(cand[0])) == 0)
			nc++;
	} else {
		for (int i = 0; dirs_[i] && nc < 8; i++) {
			char p[300];
			snprintf(p, sizeof(p), "%s/adsp/%s", dirs_[i], name);
			if (nc < 8 && map_path(p, cand[nc], sizeof(cand[0])) == 0)
				nc++;
			snprintf(p, sizeof(p), "%s/%s", dirs_[i], name);
			if (nc < 8 && map_path(p, cand[nc], sizeof(cand[0])) == 0)
				nc++;
		}
	}
	int k;
	for (k = 0; k < nc; k++) {
		if ((flags & O_ACCMODE) != O_RDONLY && !writable(cand[k])) {
			err = EACCES;
			continue;
		}
		fd = open(cand[k], flags, 0644);
		if (fd >= 0)
			break;
		err = errno;
	}
	if (fd < 0) {
		printf("fastrpc: apps_std open \"%s\" (%s%s%s) -> %s\n", name, mode, env ? ", $" : "", env ? env : "",
		       strerror(err));
		return err;
	}
	uint32_t h;
	for (h = 1; h < 64 && fds[h]; h++)
		;
	if (h == 64) {
		close(fd);
		return EMFILE;
	}
	fds[h] = fd + 1;
	*fh = h;
	printf("fastrpc: apps_std open \"%s\" (%s) -> %u (%s)\n", name, mode, h, cand[k]);
	return 0;
}

static int hfd(uint32_t h)
{
	return h > 0 && h < 64 && fds[h] ? fds[h] - 1 : -1;
}

static int32_t apps_std(struct rq *r)
{
	uint32_t fh, v;
	uint8_t *o;
	char path[320];
	struct stat st;
	int fd;
	switch (r->method) {
	case 0:	/* fopen(name, mode, rout FILE) */
	case 19: {	/* fopen_with_env(env, delim, name, mode, rout FILE) */
		const char *env = r->method == 19 ? str_in(r, 1) : NULL, *name = str_in(r, r->method == 19 ? 3 : 1),
			   *mode = str_in(r, r->method == 19 ? 4 : 2);
		if (!name || !mode || !(o = oput(r, 0, 4)))
			return AEE_EBADPARM;
		int32_t e = std_open(env, name, mode, &fh);
		if (!e)
			memcpy(o, &fh, 4);
		return e;
	}
	case 2:	/* fflush */
	case 23:	/* fsync */
		return hfd(u32at(r, 0)) < 0 ? EBADF : 0;
	case 3:	/* fclose */
		fh = u32at(r, 0);
		if ((fd = hfd(fh)) < 0)
			return EBADF;
		close(fd);
		fds[fh] = 0;
		return 0;
	case 4: {	/* fread(FILE, rout seq buf, rout bytesRead, rout bEOF) */
		uint32_t want = u32at(r, 4);
		uint8_t *buf;
		if ((fd = hfd(u32at(r, 0))) < 0)
			return EBADF;
		if (!(o = oput(r, 0, 8)) || !(buf = oput(r, 1, want)))
			return AEE_ENOMEMORY;
		ssize_t got = read(fd, buf, want);
		if (got < 0)
			return errno;
		v = (uint32_t)got;
		memcpy(o, &v, 4);
		v = (uint32_t)got < want;
		memcpy(o + 4, &v, 4);
		return 0;
	}
	case 5: {	/* fwrite(FILE, seq buf, rout bytesWritten, rout bEOF) */
		if ((fd = hfd(u32at(r, 0))) < 0)
			return EBADF;
		if (r->nin < 2 || !(o = oput(r, 0, 8)))
			return AEE_EBADPARM;
		ssize_t put = write(fd, r->in[1], r->inlen[1]);
		if (put < 0)
			return errno;
		v = (uint32_t)put;
		memcpy(o, &v, 4);
		return 0;
	}
	case 8: {	/* ftell(FILE, rout pos) */
		if ((fd = hfd(u32at(r, 0))) < 0 || !(o = oput(r, 0, 4)))
			return EBADF;
		off_t at = lseek(fd, 0, SEEK_CUR);
		v = (uint32_t)at;
		memcpy(o, &v, 4);
		return at < 0 ? errno : 0;
	}
	case 9: {	/* fseek(FILE, offset, whence) */
		int32_t offs = (int32_t)u32at(r, 4);
		uint32_t wh = u32at(r, 8);
		if ((fd = hfd(u32at(r, 0))) < 0 || wh > 2)
			return EBADF;
		return lseek(fd, offs, wh == 0 ? SEEK_SET : wh == 1 ? SEEK_CUR : SEEK_END) < 0 ? errno : 0;
	}
	case 10: {	/* flen(FILE, rout uint64) */
		if ((fd = hfd(u32at(r, 0))) < 0 || !(o = oput(r, 0, 8)) || fstat(fd, &st))
			return EBADF;
		uint64_t l = (uint64_t)st.st_size;
		memcpy(o, &l, 8);
		return 0;
	}
	case 11:	/* rewind */
		return (fd = hfd(u32at(r, 0))) < 0 ? EBADF : lseek(fd, 0, SEEK_SET) < 0 ? errno : 0;
	case 15: {	/* print_string */
		const char *s = str_in(r, 1);
		printf("fastrpc: DSP says: %s\n", s ? s : "?");
		return 0;
	}
	case 16: {	/* getenv(name, rout string val, rout valLenReq) */
		const char *s = str_in(r, 1);
		printf("fastrpc: apps_std getenv \"%s\" -> not set\n", s ? s : "?");
		return AEE_EFAILED;
	}
	case 22: {	/* fileExists(path, rout boolean) */
		const char *s = str_in(r, 1);
		if (!s || !(o = oput(r, 0, 1)) || map_path(s, path, sizeof(path)))
			return AEE_EBADPARM;
		o[0] = stat(path, &st) == 0;
		printf("fastrpc: apps_std exists \"%s\" -> %u\n", s, o[0]);
		return 0;
	}
	case 24: {	/* fremove(name) */
		const char *s = str_in(r, 1);
		if (!s || map_path(s, path, sizeof(path)))
			return AEE_EBADPARM;
		printf("fastrpc: apps_std remove \"%s\"\n", s);
		if (!writable(path))
			return EACCES;
		return unlink(path) ? errno : 0;
	}
	case 26: {	/* opendir(name, rout DIR) */
		const char *s = str_in(r, 1);
		if (!s || !(o = oput(r, 0, 8)) || map_path(s, path, sizeof(path)))
			return AEE_EBADPARM;
		uint32_t h;
		for (h = 1; h < 16 && dirs[h]; h++)
			;
		DIR *d = h < 16 ? opendir(path) : NULL;
		printf("fastrpc: apps_std opendir \"%s\" -> %s\n", s, d ? "ok" : strerror(errno));
		if (!d)
			return errno ? errno : EMFILE;
		dirs[h] = d;
		uint64_t dh = h;
		memcpy(o, &dh, 8);
		return 0;
	}
	case 27: {	/* closedir(DIR) */
		uint32_t h = u32at(r, 0);
		if (h < 1 || h >= 16 || !dirs[h])
			return EBADF;
		closedir(dirs[h]);
		dirs[h] = NULL;
		return 0;
	}
	case 28: {	/* readdir(DIR, rout DIRENT {ino; name[255]}, rout bEOF) */
		uint32_t h = u32at(r, 0);
		if (h < 1 || h >= 16 || !dirs[h] || !(o = oput(r, 0, 264)))
			return EBADF;
		struct dirent *e;
		while ((e = readdir(dirs[h])) && (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")))
			;
		if (e)
			snprintf((char *)o + 4, 255, "%s", e->d_name);
		v = e == NULL;
		memcpy(o + 260, &v, 4);
		return 0;
	}
	case 29: {	/* mkdir(name, mode) */
		const char *s = str_in(r, 1);
		if (!s || map_path(s, path, sizeof(path)))
			return AEE_EBADPARM;
		printf("fastrpc: apps_std mkdir \"%s\"\n", s);
		if (!writable(path))
			return EACCES;
		return mkdir(path, 0755) && errno != EEXIST ? errno : 0;
	}
	case 32: {	/* ftrunc(FILE, offset) */
		if ((fd = hfd(u32at(r, 0))) < 0)
			return EBADF;
		return ftruncate(fd, (off_t)u32at(r, 4)) ? errno : 0;
	}
	case 33: {	/* frename(oldname, newname) */
		const char *a = str_in(r, 1), *b = str_in(r, 2);
		char to[320];
		if (!a || !b || map_path(a, path, sizeof(path)) || map_path(b, to, sizeof(to)))
			return AEE_EBADPARM;
		printf("fastrpc: apps_std rename \"%s\" -> \"%s\"\n", a, b);
		if (!writable(path) || !writable(to))
			return EACCES;
		return rename(path, to) ? errno : 0;
	}
	case 31: {	/* stat(name, rout STAT) */
		const char *s = str_in(r, 1);
		if (!s || !(o = oput(r, 0, 96)))
			return AEE_EBADPARM;
		char dp[300];
		snprintf(dp, sizeof(dp), "%s%s", s[0] == '/' ? "" : "/usr/lib/qcom/adsp/", s);
		if (map_path(dp, path, sizeof(path)))
			return AEE_EBADPARM;
		if (stat(path, &st)) {
			printf("fastrpc: apps_std stat \"%s\" -> %s\n", s, strerror(errno));
			return errno;
		}
		uint64_t q[12] = { 0, (uint64_t)st.st_dev, (uint64_t)st.st_ino, 0, (uint64_t)st.st_rdev, (uint64_t)st.st_size,
				   (uint64_t)st.st_atime, 0, (uint64_t)st.st_mtime, 0, (uint64_t)st.st_ctime, 0 };
		uint32_t mn[2] = { (uint32_t)st.st_mode, (uint32_t)st.st_nlink };
		memcpy(o, q, 24);
		memcpy(o + 24, mn, 8);
		memcpy(o + 32, q + 4, 64);
		return 0;
	}
	}
	return -1;
}

/* ---- apps_mem: the DSP asks for heap; we give it pages through INIT_MMAP ---- */

static int32_t apps_mem(struct rq *r)
{
	uint64_t len, vadsp = 0;
	uint32_t rflags;
	uint8_t *o;
	if (r->method == 0) {	/* request_map(heapid, ion_flags, rflags, vin, len, rout vapps, rout vadsp) */
		rflags = u32at(r, 8);
		len = u32at(r, 16);
	} else if (r->method == 2) {	/* request_map64: ... rflags, pad, vin u64, len i64 */
		rflags = u32at(r, 8);
		len = u32at(r, 24) | ((uint64_t)u32at(r, 28) << 32);
	} else if (r->method == 1 || r->method == 3) {
		printf("fastrpc: apps_mem unmap (kept)\n");
		return 0;
	} else {
		return -1;
	}
	if (!(o = oput(r, 0, r->method == 0 ? 8 : 16)))
		return AEE_ENOMEMORY;
	uint64_t pa;
	uint32_t iova = len && len < (32u << 20) ? dsp_dma_alloc((uint32_t)len, &pa) : 0;
	if (!iova) {
		printf("fastrpc: apps_mem map %llu bytes (flags %#x): no memory\n", (unsigned long long)len, rflags);
		return AEE_ENOMEMORY;
	}
	struct {
		int32_t pgid;
		uint32_t flags;
		uint64_t vaddr;
		int32_t num, pad;
	} req = { (int32_t)r->p->tgid, rflags, 0, 16, 0 };
	uint64_t page[2] = { iova | ((uint64_t)SESSION_CB << 32), (len + 4095) & ~4095ull };
	struct frpc_buf b[3] = { { &req, 24 }, { page, 16 }, { &vadsp, 8 } };
	int32_t e = invoke(1, r->p->tgid, r->p->pd, 1, SC(4, 2, 1), b, 2000);
	printf("fastrpc: apps_mem map %llu bytes (flags %#x) at %#x -> DSP %#llx (%d)\n", (unsigned long long)len, rflags,
	       iova, (unsigned long long)vadsp, e);
	if (e)
		return e;
	if (r->method == 0) {
		uint32_t v[2] = { 0, (uint32_t)vadsp };
		memcpy(o, v, 8);
	} else {
		uint64_t v[2] = { 0, vadsp };
		memcpy(o, v, 16);
	}
	return 0;
}

/* ---- dispatch ---- */

static const char *ifaces[] = { "apps_remotectl", "apps_std", "apps_mem", "adspmsgd_apps" };

static int32_t serve(struct rq *r)
{
	switch (r->handle) {
	case 0:
		if (r->method == 0) {	/* open(name, rout handle, rout seq dlerror, rout nErr) */
			const char *s = str_in(r, 1);
			uint8_t *o = oput(r, 0, 8);
			oput(r, 1, u32at(r, 4));
			if (!s || !o)
				return AEE_EBADPARM;
			for (uint32_t i = 1; i < sizeof(ifaces) / sizeof(ifaces[0]); i++)
				if (!strcmp(s, ifaces[i])) {
					memcpy(o, &i, 4);
					printf("fastrpc: %s: DSP opens \"%s\" -> %u\n", r->p->name, s, i);
					return 0;
				}
			printf("fastrpc: %s: DSP opens \"%s\": not here\n", r->p->name, s);
			int32_t e = AEE_EUNABLETOLOAD;
			memcpy(o + 4, &e, 4);
			return e;
		}
		if (r->method == 1) {	/* close(handle, rout seq dlerror, rout nErr) */
			oput(r, 0, 4);
			oput(r, 1, u32at(r, 4));
			return 0;
		}
		return -1;
	case 1:
		return apps_std(r);
	case 2:
		return apps_mem(r);
	case 3:
		if (r->method == 0 && r->nin > 1) {	/* log(octets) */
			char line[512];
			uint32_t n = r->inlen[1] < sizeof(line) - 1 ? r->inlen[1] : (uint32_t)sizeof(line) - 1, k = 0;
			for (uint32_t i = 0; i < n; i++)
				if (r->in[1][i] >= 32 && r->in[1][i] < 127)
					line[k++] = (char)r->in[1][i];
				else if (k && line[k - 1] != ' ')
					line[k++] = ' ';
			line[k] = 0;
			printf("fastrpc: DSP log: %s\n", line);
			return 0;
		}
		return -1;
	}
	return -1;
}

/* the reverse call that next2 brought: decode, serve, answer with the next next2 */
static void reverse_call(struct proc *p)
{
	struct rq r = { .p = p };
	uint32_t rctx = p->prim_out[0], len = p->prim_out[3];
	r.handle = p->prim_out[1];
	r.sc = p->prim_out[2];
	r.method = SC_METHOD(r.sc);
	r.nin = SC_IN(r.sc);
	r.nout = SC_OUT(r.sc);
	int32_t res = -1;
	ouse = 0;
	p->calls++;
	if (len > INBUF_CAP) {
		printf("fastrpc: %s: reverse call of %u input bytes: too big\n", p->name, len);
		res = AEE_ENOMEMORY;
		r.nout = 0;
		goto answer;
	}
	uint32_t pos = 0;
	for (uint32_t i = 0; i < r.nin; i++) {
		uint32_t sz;
		if (pos + 4 > len)
			break;
		memcpy(&sz, p->inbufs + pos, 4);
		pos += 4;
		if (sz)
			pos = (pos + 7) & ~7u;
		if (pos + sz > len)
			break;
		r.in[i] = p->inbufs + pos;
		r.inlen[i] = sz;
		pos += sz;
	}
	r.prim = r.nin ? r.in[0] : NULL;
	r.primlen = r.nin ? r.inlen[0] : 0;
	if (r.method == 31 && r.primlen >= 4) {
		memcpy(&r.method, r.prim, 4);
		r.prim += 4;
		r.primlen -= 4;
	}
	if (SC_HANDLES(r.sc)) {
		res = AEE_EUNSUPPORTED;
	} else {
		res = serve(&r);
		if (res == -1) {
			printf("fastrpc: %s: no %s method %u (sc %08x, handle %u)\n", p->name,
			       r.handle < 4 ? ifaces[r.handle] : "?", r.method, r.sc, r.handle);
			res = AEE_EUNSUPPORTED;
		}
	}
answer:;
	/* answers: for each out-buffer {u32 length, pad to 8 if any, data} */
	uint32_t o = 0;
	for (uint32_t i = 0; i < r.nout; i++) {
		uint32_t sz = res ? 0 : r.outlen[i];
		if (o + 16 + sz > OUT_CAP)
			break;
		memcpy(p->ret + o, &sz, 4);
		o += 4;
		if (sz) {
			uint32_t a = (o + 7) & ~7u;
			memset(p->ret + o, 0, a - o);
			o = a;
			memcpy(p->ret + o, r.out[i], sz);
			o += sz;
		}
	}
	p->ret_len = o;
	next2(p, rctx, (uint32_t)res);
}

/* ---- public ---- */

int frpc_start(void)
{
	if (started)
		return 0;
	for (int s = 0; s < NSLOT; s++)
		if (!(slot[s].iova = dsp_dma_alloc(SLOT_SIZE, &slot[s].pa)))
			return -1;
	adsp_link_want(CHAN, rx);
	started = 1;
	return 0;
}

int frpc_channel_open(void)
{
	return adsp_link_is_open(CHAN);
}

/* remotectl.open("adsp_default_listener") then register(), init2(), and the first next2 */
static int listener_start(struct proc *p)
{
	uint32_t h = 0, ev[2] = { 0, 0 };
	char err[64];
	const char lname[] = "adsp_default_listener";
	uint32_t pin[2] = { sizeof(lname), sizeof(err) };
	struct frpc_buf o[4] = { { pin, 8 }, { (void *)lname, sizeof(lname) }, { ev, 8 }, { err, sizeof(err) } };
	int32_t e = invoke(0, p->tgid, p->pd, 0, SC(0, 2, 2), o, 3000);
	h = ev[0];
	printf("fastrpc: %s: open adsp_default_listener -> %d, handle %#x, err %d\n", p->name, e, h, (int32_t)ev[1]);
	if (e)
		goto fail;
	e = invoke(0, p->tgid, p->pd, h, SC(0, 0, 0), NULL, 3000);
	printf("fastrpc: %s: default listener register -> %d\n", p->name, e);
	if (e)
		goto fail;
	e = invoke(0, p->tgid, p->pd, 3, SC(3, 0, 0), NULL, 3000);
	printf("fastrpc: %s: listener init2 -> %d\n", p->name, e);
	if (e)
		goto fail;
	p->ret_len = 0;
	return next2(p, 0, 0xffffffffu);
fail:
	p->state = 2;
	return -1;
}

/* attach to a static PD (pd 0 root, 2 sensors) and start its listener */
int frpc_attach(const char *name, uint32_t pd)
{
	struct proc *p = proc_for(name, pd);
	if (!p)
		return procs[pd == 2 ? 0 : pd == 1 ? 1 : 2].state == 1 ? 0 : -1;
	uint32_t tgid = p->tgid;
	struct frpc_buf a[1] = { { &tgid, 4 } };
	int32_t e = invoke(1, p->tgid, pd, 1, SC(0, 1, 0), a, 3000);
	printf("[%6llu] fastrpc: %s: attach (pd %u, tgid %u) -> %d\n", (unsigned long long)adsp_link_ms(), name, pd,
	       p->tgid, e);
	if (e) {
		p->state = 2;
		return -1;
	}
	return listener_start(p);
}

/*
 * Create a static PD by name ("audiopd": pd 1), as adsprpc's INIT_CREATE_STATIC: handle 1 (process
 * group), method 8, in {pgid, name length, pages}, the name, one page {addr, size} (the remote heap,
 * physical, already hyp-assigned to the DSP; none if heap_len is 0), from the kernel. Then its listener, like an attached PD's.
 */
int frpc_create_static(const char *name, uint32_t pd, uint64_t heap_pa, uint32_t heap_len)
{
	struct proc *p = proc_for(name, pd);
	if (!p)
		return procs[pd == 2 ? 0 : pd == 1 ? 1 : 2].state == 1 ? 0 : -1;
	uint32_t in[3] = { p->tgid, (uint32_t)strlen(name) + 1, heap_len ? 1u : 0u };
	uint64_t page[2] = { heap_pa, heap_len };
	struct frpc_buf a[3] = { { in, 12 }, { (void *)name, in[1] }, { page, 16 } };
	int32_t e = invoke(1, p->tgid, pd, 1, SC(8, 3, 0), a, 5000);
	printf("[%6llu] fastrpc: %s: create static PD (pd %u, tgid %u, heap %u bytes) -> %d\n",
	       (unsigned long long)adsp_link_ms(), name, pd, p->tgid, heap_len, e);
	if (e) {
		p->state = 2;
		return -1;
	}
	return listener_start(p);
}

void frpc_poll(void)
{
	for (int i = 0; i < 3; i++) {
		struct proc *p = &procs[i];
		if (p->state != 1 || !slot[p->slot].done)
			continue;
		int32_t e = invoke_finish(p->slot);
		if (e) {
			printf("[%6llu] fastrpc: %s: next2 -> %d: listener stopped after %u calls\n",
			       (unsigned long long)adsp_link_ms(), p->name, e, p->calls);
			p->state = 2;
			continue;
		}
		reverse_call(p);
	}
}

unsigned frpc_calls(void)
{
	return procs[0].calls + procs[1].calls + procs[2].calls;
}
