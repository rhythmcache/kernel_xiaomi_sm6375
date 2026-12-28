/* Crafted LZ4 streams to probe in-place margin safety (plain C vs fixed asm+C). */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "lz4.h"

static uint64_t rs = 0xdeadbeefcafebabeULL;
static uint64_t rnd(void) { uint64_t x = rs; x ^= x<<13; x ^= x>>7; x ^= x<<17; return rs = x; }

static uint8_t *guarded_alloc(size_t size, void **base, size_t *maplen)
{
	size_t pgsz = (size_t)sysconf(_SC_PAGESIZE);
	size_t n = (size + pgsz - 1) / pgsz;
	*maplen = (n + 2) * pgsz;
	uint8_t *p = mmap(NULL, *maplen, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED) { perror("mmap"); exit(1); }
	if (mprotect(p, pgsz, PROT_NONE) || mprotect(p + pgsz + n * pgsz, pgsz, PROT_NONE)) { perror("mprotect"); exit(1); }
	*base = p; return p + pgsz;
}

/* Append a valid sequence: ll literals followed by match of length ml (offset off).
 * If last==1, emit final literal run of length ll and no match/offset. */
static int emit_seq(uint8_t *dst, int *ip, int *op, int ll, int ml, int off, int last)
{
	int p = *ip;
	uint8_t tok = ((ll < 15 ? ll : 15) << 4) | (last ? 0 : (ml - 4 < 15 ? ml - 4 : 15));
	dst[p++] = tok;
	int r = ll - (ll < 15 ? ll : 15);
	while (r >= 255) { dst[p++] = 255; r -= 255; }
	if (r > 0) dst[p++] = r;
	for (int i = 0; i < ll; i++) dst[p++] = (uint8_t)(rnd() & 0xff);
	*op += ll;
	if (last) { *ip = p; return 0; }
	dst[p++] = off & 0xff; dst[p++] = (off >> 8) & 0xff;
	r = ml - 4 - (ml - 4 < 15 ? ml - 4 : 15);
	while (r >= 255) { dst[p++] = 255; r -= 255; }
	if (r > 0) dst[p++] = r;
	*op += ml;
	*ip = p;
	return 0;
}

int main(int argc, char **argv)
{
	int burst_ml = argc > 1 ? atoi(argv[1]) : 529;
	int pofs_out = argc > 2 ? atoi(argv[2]) : 3885;
	int outsize = 4259;
	int buf_size = 8192;
	void *base; size_t maplen;
	uint8_t *buf = guarded_alloc(buf_size, &base, &maplen);
	uint8_t *csrc = malloc(16384);
	uint8_t *ref = malloc(outsize);

	/* Craft: early huge match (burst_ml) from offset=1 (needs prior output, so
	 * emit 8 literal bytes first), then pad with small literal+match sequences
	 * and finish with a final literal run. Target clen=4096, outsize=4259. */
	int ip = 0, op = 0;
	emit_seq(csrc, &ip, &op, 8, burst_ml, 1, 0);
	while (op + 300 < outsize) {
		int ll = 1 + (int)(rnd() % 12);
		int ml = 4 + (int)(rnd() % 14);
		int off = 1 + (int)(rnd() % op);
		if (off > 65535) off = 65535;
		emit_seq(csrc, &ip, &op, ll, ml, off, 0);
	}
	int last_ll = outsize - op;
	if (last_ll < 5 || last_ll > 14 + 255*3) { fprintf(stderr, "bad last_ll=%d\n", last_ll); return 1; }
	emit_seq(csrc, &ip, &op, last_ll, 0, 0, 1);
	int clen = ip;
	printf("crafted: burst_ml=%d clen=%d op=%d pofs_out=%d margin=%d src_off=%d\n",
	       burst_ml, clen, op, pofs_out, buf_size - (pofs_out + outsize), buf_size - clen);
	if (op != outsize || clen > buf_size) return 1;

	int rref = LZ4_decompress_safe_generic((char *)csrc, (char *)ref, clen, outsize);
	printf("out-of-place C ref=%d\n", rref);
	if (rref != outsize) return 1;

	int src_off = buf_size - clen;
	memset(buf, 0xA5, buf_size);
	memcpy(buf + src_off, csrc, clen);
	int rc = LZ4_decompress_safe_generic((char *)(buf + src_off), (char *)(buf + pofs_out), clen, outsize);
	int cm = (rc == rref) && !memcmp(buf + pofs_out, ref, outsize);
	printf("C generic in-place: %d match_ref=%d", rc, cm);
	if (!cm) for (int i = 0; i < outsize; i++) if (buf[pofs_out+i] != ref[i]) { printf(" first_diff=%d got=%02x want=%02x", i, buf[pofs_out+i], ref[i]); break; }
	printf("\n");

	memset(buf, 0xA5, buf_size);
	memcpy(buf + src_off, csrc, clen);
	int rh = LZ4_decompress_safe((char *)(buf + src_off), (char *)(buf + pofs_out), clen, outsize);
	int hm = (rh == rref) && !memcmp(buf + pofs_out, ref, outsize);
	printf("fixed asm+C in-place: %d match_ref=%d", rh, hm);
	if (!hm) for (int i = 0; i < outsize; i++) if (buf[pofs_out+i] != ref[i]) { printf(" first_diff=%d got=%02x want=%02x", i, buf[pofs_out+i], ref[i]); break; }
	printf("\n");

	free(csrc); free(ref); munmap(base, maplen);
	return 0;
}
