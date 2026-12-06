/*
 * PROBE=log: read the previous kernel's console text out of RAM.
 *
 * After XNU hangs, a forced restart into fastboot usually leaves DRAM
 * contents intact. This scans the kernel's RAM bank (mapped Normal
 * write-back, like Linux maps it) for text the kernel printed, and shows
 * what follows the last line we saw on screen. Read-only: nothing in RAM
 * or on storage is written.
 */
#include <stdint.h>
#include "console.h"
#include "device.h"
#include "logscan.h"

#define MAX_HITS	8
#define RUN_MAX		(256 * 1024)	/* longest text run we measure per hit */

/*
 * Needles are stored XOR 0x5a and decoded on the stack: the plain strings must
 * not be in this image, because fastboot keeps a copy of the downloaded boot
 * image in high RAM and the scan would find its own needles there.
 */
#define NX(c) ((char)((c) ^ 0x5a))
static const char x_last[] = { NX('S'),NX('W'),NX('E'),NX('E'),NX('T'),NX(' '),NX('F'),NX('B'),NX(':'),NX(' '),
	NX('A'),NX('p'),NX('p'),NX('l'),NX('e'),NX('C'),NX('L'),NX('C'),NX('D'),NX(' '),NX('1'),NX('0'),NX('8'),NX('0'), 0 };
/* Only in the XNU image itself (version string): proves RAM kept the last kernel. */
static const char x_kern[] = { NX('D'),NX('a'),NX('r'),NX('w'),NX('i'),NX('n'),NX(' '),NX('K'),NX('e'),NX('r'),
	NX('n'),NX('e'),NX('l'),NX(' '),NX('V'),NX('e'),NX('r'),NX('s'),NX('i'),NX('o'),NX('n'), 0 };

static void unx(char *out, const char *in)
{
	while (*in)
		*out++ = *in++ ^ 0x5a;
	*out = 0;
}

static int printable(uint8_t c)
{
	return (c >= 0x20 && c < 0x7f) || c == '\n' || c == '\t';
}

static int match(const uint8_t *p, const uint8_t *end, const char *n)
{
	for (; *n; n++, p++)
		if (p >= end || *p != (uint8_t)*n)
			return 0;
	return 1;
}

/* Bytes of mostly-printable text starting at p (stops at 64 bytes of junk). */
static uint32_t text_run(const uint8_t *p, const uint8_t *end)
{
	uint32_t n = 0, bad = 0;
	while (p + n < end && n < RUN_MAX) {
		if (printable(p[n]))
			bad = 0;
		else if (++bad >= 64)
			return n - bad + 1;
		n++;
	}
	return n;
}

/* Print text from p, wrapping at the screen width, until junk or the screen is full. */
static void dump_text(const uint8_t *p, uint32_t len)
{
	char line[96];
	int cols = con_cols(), n = 0;
	if (cols > (int)sizeof(line) - 1)
		cols = sizeof(line) - 1;
	for (uint32_t i = 0; i < len && con_rows_left() > 1; i++) {
		uint8_t c = p[i];
		if (c == '\n' || n == cols) {
			line[n] = 0;
			con_line(line, WHITE);
			n = 0;
			if (c == '\n')
				continue;
		}
		line[n++] = (c >= 0x20 && c < 0x7f) ? (char)c : (c == '\t' ? ' ' : '.');
	}
	if (n && con_rows_left() > 0) {
		line[n] = 0;
		con_line(line, WHITE);
	}
}

void probe_log(uint64_t lo, uint64_t hi)
{
	const uint8_t *base = (const uint8_t *)(uintptr_t)lo, *end = (const uint8_t *)(uintptr_t)hi;
	const uint64_t want = 0x0101010101010101ULL * (uint8_t)'S';
	const uint64_t want2 = 0x0101010101010101ULL * (uint8_t)'D';
	char needle_last[sizeof(x_last)], needle_kern[sizeof(x_kern)];
	const uint8_t *kern_at = 0;
	unx(needle_last, x_last);
	unx(needle_kern, x_kern);
	const uint8_t *hits[MAX_HITS];
	uint32_t runs[MAX_HITS];
	int nhits = 0, nboot = 0;

	for (const uint8_t *p = base; p < end; p += 8) {
		uint64_t w = *(const uint64_t *)p;
		uint64_t a = w ^ want, b = w ^ want2;
		/* any zero byte in a or b: a candidate first character in this word */
		if (!(((a - 0x0101010101010101ULL) & ~a) & 0x8080808080808080ULL) &&
		    !(((b - 0x0101010101010101ULL) & ~b) & 0x8080808080808080ULL))
			continue;
		for (int k = 0; k < 8; k++) {
			if (p[k] == 'S' && match(p + k, end, needle_last) && nhits < MAX_HITS) {
				hits[nhits] = p + k;
				runs[nhits] = text_run(p + k, end);
				nhits++;
			} else if (p[k] == 'D' && match(p + k, end, needle_kern)) {
				if (!nboot++)
					kern_at = p + k;
			}
		}
	}

	con_str("RAM", nboot ? "kernel image still in RAM" : "no kernel image: RAM wiped by reset?");
	con_hex2("MARKS", "kernel=", nboot, "last=", nhits);
	if (kern_at) {
		con_hex2(" kern", "pa=", (uint32_t)((uintptr_t)kern_at >> 4), 0, 0);
		dump_text(kern_at, 64 < text_run(kern_at, end) ? 64 : text_run(kern_at, end));
	}
	int best = -1;
	for (int i = 0; i < nhits; i++) {
		con_hex2(" hit", "pa=", (uint32_t)((uintptr_t)hits[i] >> 4), "len=", runs[i]);
		if (best < 0 || runs[i] > runs[best])
			best = i;
	}
	con_skip();
	if (best < 0) {
		con_str("LOG", "last line not found");
		return;
	}
	con_line("--- text after the last line seen (pa>>4 above) ---", YELLOW);
	dump_text(hits[best], runs[best]);
}
