/*
 * gputest: the Adreno 619 user client (GauguinGPU, xnu/patches/0097) without
 * Turnip, run as root over SSH. After ios-flame's phone/turnip/v2test.cpp (MIT).
 *
 *   gputest          device info; two buffers: CPU write + read back through the
 *                    write-combined mapping (at once, 200 ms later, a second
 *                    mapping); a GPU CP_MEM_WRITE from an IB in one into the
 *                    other; 2000 small submits (the ring wraps) with their
 *                    fences; GPU timestamps; buffer free
 *   gputest import   also a CP_MEM_WRITE into an imported malloc'd buffer
 *                    (needs EL0 dc civac: may die with SIGILL)
 *
 * The iPhoneOS SDK has no IOKit headers: the few calls are declared here.
 */
#include <mach/mach.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "NativeAdrenoABI.h"

extern "C" {
typedef mach_port_t io_object_t, io_service_t, io_connect_t;
typedef const struct __CFDictionary *CFDictionaryRef;
CFDictionaryRef IOServiceMatching(const char *name);
io_service_t IOServiceGetMatchingService(mach_port_t main, CFDictionaryRef matching);
kern_return_t IOServiceOpen(io_service_t service, task_port_t owning, uint32_t type, io_connect_t *connect);
kern_return_t IOServiceClose(io_connect_t connect);
kern_return_t IOConnectCallStructMethod(mach_port_t connection, uint32_t selector, const void *in, size_t inCnt,
					void *out, size_t *outCnt);
kern_return_t IOConnectMapMemory64(io_connect_t connect, uint32_t type, task_port_t into, mach_vm_address_t *at,
				   mach_vm_size_t *size, uint32_t options);
}
#define kIOMapAnywhere          0x1u
#define kIOMapWriteCombineCache 0x400u

static io_connect_t conn;

static kern_return_t call(uint32_t method, const void *in, size_t isz, void *out, size_t osz)
{
	uint8_t buf[8 + sizeof(NativeAdrenoAbiSubmit)];
	uint32_t hdr[2] = { 0x4e544e4c, method };
	memcpy(buf, hdr, 8);
	if (isz)
		memcpy(buf + 8, in, isz);
	size_t o = osz;
	return IOConnectCallStructMethod(conn, 0, buf, 8 + isz, osz ? out : NULL, osz ? &o : NULL);
}

static uint32_t parity(uint32_t v)
{
	return (0x9669 >> (0xf & (v ^ (v >> 4) ^ (v >> 8) ^ (v >> 12) ^ (v >> 16) ^ (v >> 20) ^ (v >> 24) ^ (v >> 28)))) & 1;
}

static uint32_t pkt7(uint32_t op, uint32_t cnt)
{
	return 0x70000000u | cnt | parity(cnt) << 15 | (op & 0x7f) << 16 | parity(op) << 23;
}

static uint64_t now_us(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000;
}

struct bo { uint64_t handle, iova; uint32_t *map; };

static int alloc(struct bo *b, uint64_t bytes, uint64_t iova)
{
	NativeAdrenoAbiBoAlloc a = { .bytes = bytes, .align_log2 = 12, .contiguous = 0 };
	NativeAdrenoAbiBoAllocReply ar;
	kern_return_t kr = call(NativeAdrenoMethodBoAlloc, &a, sizeof(a), &ar, sizeof(ar));
	if (kr) { printf("FAIL BoAlloc %x\n", kr); return -1; }
	NativeAdrenoAbiBoMap m = { .handle = ar.handle, .iova = iova, .permissions = 3, .writeback = 0, .shareability = 2, .reserved = 0 };
	NativeAdrenoAbiBoMapReply mr;
	kr = call(NativeAdrenoMethodBoMap, &m, sizeof(m), &mr, sizeof(mr));
	if (kr) { printf("FAIL BoMap %x\n", kr); return -1; }
	NativeAdrenoAbiBoCpuMap c = { .handle = ar.handle };
	NativeAdrenoAbiBoCpuMapReply cr;
	kr = call(NativeAdrenoMethodBoCpuMap, &c, sizeof(c), &cr, sizeof(cr));
	if (kr) { printf("FAIL BoCpuMap %x\n", kr); return -1; }
	mach_vm_address_t addr = 0;
	mach_vm_size_t len = 0;
	kr = IOConnectMapMemory64(conn, cr.token, mach_task_self(), &addr, &len, kIOMapAnywhere | kIOMapWriteCombineCache);
	if (kr) { printf("FAIL map %x\n", kr); return -1; }
	b->handle = ar.handle;
	b->iova = iova;
	b->map = (uint32_t *)addr;
	return 0;
}

static int check(const char *what, const uint32_t *p, uint32_t n, uint32_t seed)
{
	uint32_t bad = 0;
	for (uint32_t i = 0; i < n; i++)
		bad += p[i] != seed + i;
	printf("%s %s: %u of %u words wrong (word 0 = %08x)\n", bad ? "FAIL" : "PASS", what, bad, n, p[0]);
	return bad != 0;
}

static kern_return_t submit(const struct bo *ib, uint32_t dwords, uint64_t *fence)
{
	NativeAdrenoAbiSubmit s;
	memset(&s, 0, sizeof(s));
	s.buffer_count = 1;
	s.buffers[0].handle = ib->handle;
	s.buffers[0].iova = ib->iova;
	s.buffers[0].bytes = 4ull * dwords;
	NativeAdrenoAbiSubmitReply sr;
	kern_return_t kr = call(NativeAdrenoMethodSubmit, &s, sizeof(s), &sr, sizeof(sr));
	*fence = kr ? 0 : sr.fence;
	return kr;
}

static kern_return_t wait_fence(uint64_t fence, uint64_t ns)
{
	NativeAdrenoAbiWaitFence wf = { .fence = fence, .timeout_ns = ns };
	return call(NativeAdrenoMethodWaitFence, &wf, sizeof(wf), NULL, 0);
}

/* GPU: CP_MEM_WRITE of 4 words to dst, via an IB at the start of ib */
static int gpu_write(struct bo *ib, uint64_t dst, const char *what, volatile uint32_t *dstmap)
{
	uint32_t *w = ib->map;
	w[0] = pkt7(0x3d, 6);
	w[1] = (uint32_t)dst;
	w[2] = (uint32_t)(dst >> 32);
	w[3] = 0xcafe0001; w[4] = 0xcafe0002; w[5] = 0xcafe0003; w[6] = 0xcafe0004;
	__asm__ volatile("dsb sy" ::: "memory");
	uint64_t fence, t0 = now_us();
	kern_return_t kr = submit(ib, 7, &fence);
	if (kr) { printf("FAIL submit %x\n", kr); return 1; }
	kr = wait_fence(fence, 1000000000ull);
	uint64_t t = now_us() - t0;
	if (kr) { printf("FAIL wait fence %llu: %x\n", (unsigned long long)fence, kr); return 1; }
	int ok = dstmap[0] == 0xcafe0001 && dstmap[3] == 0xcafe0004;
	printf("%s %s: GPU wrote %08x %08x %08x %08x (fence %llu, %llu us)\n", ok ? "PASS" : "FAIL", what, dstmap[0],
	       dstmap[1], dstmap[2], dstmap[3], (unsigned long long)fence, (unsigned long long)t);
	return !ok;
}

/* n submits, each an IB of one CP_MEM_WRITE of its index into dst[i % 1024]; then all checked */
static int many(struct bo *ib, struct bo *dst, unsigned n)
{
	const unsigned per = 1024;
	for (unsigned i = 0; i < per; i++) {
		uint64_t d = dst->iova + 4ull * i;
		uint32_t *w = ib->map + 8 * i;  /* 32-byte IBs */
		w[0] = pkt7(0x3d, 3);
		w[1] = (uint32_t)d;
		w[2] = (uint32_t)(d >> 32);
		w[3] = 0;
		dst->map[i] = 0;
	}
	__asm__ volatile("dsb sy" ::: "memory");
	uint64_t first = 0, last = 0, t0 = now_us();
	for (unsigned i = 0; i < n; i++) {
		unsigned k = i % per;
		struct bo one = { ib->handle, ib->iova + 32ull * k, NULL };
		if (k == 0 && i) {
			/* the IBs are reused: wait for the previous round before rewriting the values */
			if (wait_fence(last, 1000000000ull)) { printf("FAIL many: wait %llu\n", (unsigned long long)last); return 1; }
		}
		ib->map[8 * k + 3] = 0x5000000 + i;
		__asm__ volatile("dsb sy" ::: "memory");
		uint64_t f;
		kern_return_t kr = submit(&one, 4, &f);
		if (kr) { printf("FAIL many: submit %u: %x\n", i, kr); return 1; }
		if (i && f != last + 1) { printf("FAIL many: fence %llu after %llu\n", (unsigned long long)f, (unsigned long long)last); return 1; }
		if (!i)
			first = f;
		last = f;
	}
	if (wait_fence(last, 1000000000ull)) { printf("FAIL many: final wait %llu\n", (unsigned long long)last); return 1; }
	uint64_t t = now_us() - t0;
	unsigned bad = 0;
	for (unsigned k = 0; k < per && k < n; k++) {
		unsigned i = (n - 1) - ((n - 1 - k) % per);     /* the last submit that wrote slot k */
		bad += dst->map[k] != 0x5000000 + i;
	}
	printf("%s %u submits (fences %llu..%llu) in %llu us (%llu us each), %u of %u slots wrong\n", bad ? "FAIL" : "PASS",
	       n, (unsigned long long)first, (unsigned long long)last, (unsigned long long)t, (unsigned long long)(t / n), bad,
	       n < per ? n : per);
	return bad != 0;
}

int main(int argc, char **argv)
{
	io_service_t s = IOServiceGetMatchingService(MACH_PORT_NULL, IOServiceMatching("GauguinGPU"));
	kern_return_t kr = s ? IOServiceOpen(s, mach_task_self(), 0x4147, &conn) : KERN_FAILURE;
	if (!s || kr) {
		printf("FAIL open: service %x, kr %x\n", s, kr);
		return 1;
	}
	NativeAdrenoAbiParams q;
	NativeAdrenoAbiDeviceInfo info;
	if (call(NativeAdrenoMethodQuery, NULL, 0, &q, sizeof(q)) || call(NativeAdrenoMethodGetDeviceInfo, NULL, 0, &info, sizeof(info))) {
		printf("FAIL query / device info\n");
		return 1;
	}
	printf("abi %u, va bits %u, pa bits %u, max bo %llu MB\n", q.abi_version, q.input_bits, q.output_bits,
	       (unsigned long long)(q.max_bo_bytes >> 20));
	printf("chip %08x, gmem %u KB at %llx, window %llx + %llx, hbb %u, ubwc %u swizzle %x\n", info.chip_id,
	       info.gmem_bytes >> 10, (unsigned long long)info.gmem_base, (unsigned long long)info.va_start,
	       (unsigned long long)info.va_size, info.highest_bank_bit, info.ubwc_version, info.ubwc_swizzle);
	NativeAdrenoAbiTimestamp ts0, ts1;
	call(NativeAdrenoMethodGetTimestamp, NULL, 0, &ts0, sizeof(ts0));

	int fails = 0;
	struct bo a, b;
	if (alloc(&a, 65536, info.va_start) || alloc(&b, 65536, info.va_start + 0x100000))
		return 1;
	const uint32_t n = 16384;
	for (uint32_t i = 0; i < n; i++)
		a.map[i] = 0x10000000 + i;
	fails += check("CPU write, read back at once", a.map, n, 0x10000000);
	usleep(200000);
	fails += check("CPU write, read back 200 ms later", a.map, n, 0x10000000);
	NativeAdrenoAbiBoCpuMap c = { .handle = a.handle };
	NativeAdrenoAbiBoCpuMapReply cr;
	mach_vm_address_t addr = 0;
	mach_vm_size_t len = 0;
	if (!call(NativeAdrenoMethodBoCpuMap, &c, sizeof(c), &cr, sizeof(cr)) &&
	    !IOConnectMapMemory64(conn, cr.token, mach_task_self(), &addr, &len, kIOMapAnywhere | kIOMapWriteCombineCache))
		fails += check("second mapping", (uint32_t *)addr, n, 0x10000000);
	else
		fails++, printf("FAIL second mapping\n");
	memset(b.map, 0, 64);
	fails += gpu_write(&a, b.iova, "CP_MEM_WRITE into a WC buffer", b.map);
	fails += many(&a, &b, 2000);

	if (argc > 1 && !strcmp(argv[1], "import")) {
		uint32_t *host;
		posix_memalign((void **)&host, 16384, 65536);
		memset(host, 0, 65536);
		for (uint32_t i = 0; i < 65536; i += 64)
			__asm__ volatile("dc civac, %0" :: "r"((char *)host + i) : "memory");
		__asm__ volatile("dsb sy" ::: "memory");
		NativeAdrenoAbiBoImport im = { .address = (uint64_t)(uintptr_t)host, .bytes = 65536 };
		NativeAdrenoAbiBoAllocReply ir;
		NativeAdrenoAbiBoMapReply mr;
		if ((kr = call(NativeAdrenoMethodBoImport, &im, sizeof(im), &ir, sizeof(ir)))) {
			printf("FAIL BoImport %x\n", kr);
			fails++;
		} else {
			NativeAdrenoAbiBoMap m = { .handle = ir.handle, .iova = info.va_start + 0x200000, .permissions = 3,
						   .writeback = 0, .shareability = 2, .reserved = 0 };
			if ((kr = call(NativeAdrenoMethodBoMap, &m, sizeof(m), &mr, sizeof(mr)))) {
				printf("FAIL import map %x\n", kr);
				fails++;
			} else {
				gpu_write(&a, m.iova, "CP_MEM_WRITE into imported memory (before invalidate)", host);
				__asm__ volatile("dc civac, %0" :: "r"(host) : "memory");
				__asm__ volatile("dsb sy" ::: "memory");
				printf("%s imported memory after dc civac: %08x %08x\n", host[0] == 0xcafe0001 ? "PASS" : "FAIL",
				       host[0], host[3]);
				fails += host[0] != 0xcafe0001;
			}
		}
	}

	call(NativeAdrenoMethodGetTimestamp, NULL, 0, &ts1, sizeof(ts1));
	printf("%s GPU timestamp %llu -> %llu (%+lld ticks of 19.2 MHz)\n", ts1.ticks > ts0.ticks ? "PASS" : "FAIL",
	       (unsigned long long)ts0.ticks, (unsigned long long)ts1.ticks, (long long)(ts1.ticks - ts0.ticks));
	fails += ts1.ticks <= ts0.ticks;
	NativeAdrenoAbiBoFree fa = { .handle = a.handle }, fb = { .handle = b.handle };
	if (call(NativeAdrenoMethodBoFree, &fa, sizeof(fa), NULL, 0) || call(NativeAdrenoMethodBoFree, &fb, sizeof(fb), NULL, 0))
		fails++, printf("FAIL BoFree\n");
	NativeAdrenoAbiStatus st;
	call(NativeAdrenoMethodGetStatus, NULL, 0, &st, sizeof(st));
	printf("faults %llu\n", (unsigned long long)st.faults);
	printf("%s: %d failed\n", fails ? "FAIL" : "ALL PASS", fails);
	IOServiceClose(conn);
	return fails != 0;
}
