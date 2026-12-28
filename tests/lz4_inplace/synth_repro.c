/* Explore margin=48 plain-C wrong-data behaviour with synthetic streams.
 * True EROFS inplace layout: compressed stream ends at buffer end (8192),
 * output starts at pofs_out, input at 8192 - clen.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "lz4.h"

static uint64_t rng_state = 0x123456789abcdefULL;
static uint64_t xorshift64(void)
{
	uint64_t x = rng_state;
	x ^= x << 13; x ^= x >> 7; x ^= x << 17;
	return rng_state = x;
}

static uint8_t *guarded_alloc(size_t size, void **base, size_t *maplen)
{
	size_t pgsz = (size_t)sysconf(_SC_PAGESIZE);
	size_t n = (size + pgsz - 1) / pgsz;
	*maplen = (n + 2) * pgsz;
	uint8_t *p = mmap(NULL, *maplen, PROT_READ | PROT_WRITE,
			  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED) { perror("mmap"); exit(1); }
	if (mprotect(p, pgsz, PROT_NONE) || mprotect(p + pgsz + n * pgsz, pgsz, PROT_NONE)) { perror("mprotect"); exit(1); }
	*base = p; return p + pgsz;
}

int main(int argc, char **argv)
{
	unsigned int outsize = argc > 1 ? strtoul(argv[1], NULL, 0) : 4259;
	unsigned int pofs_out = argc > 2 ? strtoul(argv[2], NULL, 0) : 3885;
	unsigned int mode = argc > 3 ? strtoul(argv[3], NULL, 0) : 0;
	int buf_size = 8192;
	void *base; size_t maplen;
	uint8_t *buf = guarded_alloc(buf_size, &base, &maplen);
	uint8_t *plain = malloc(outsize);
	uint8_t *csrc = malloc(buf_size);
	uint8_t *ref = malloc(outsize);

	for (unsigned i = 0; i < outsize; i++) {
		if (mode == 0) plain[i] = (uint8_t)(xorshift64() % 16);
		else if (mode == 1) plain[i] = (uint8_t)(xorshift64() & 0xff);
		else if (mode == 2) plain[i] = (i < 256) ? (uint8_t)i : plain[i - 256];
		else if (mode == 3) plain[i] = (uint8_t)(xorshift64() % 4);
		else if (mode == 4) plain[i] = (i >= 103 && i % 103 < 90) ? plain[i - 103] : (uint8_t)(xorshift64() & 0xff);
		else plain[i] = (uint8_t)(xorshift64() % 8);
	}
	void *wrkmem = malloc(1 << 16);
	int clen = LZ4_compress_default((char *)plain, (char *)csrc, outsize, buf_size, wrkmem);
	free(wrkmem);
	printf("mode=%u outsize=%u pofs_out=%u margin=%d clen=%d src_off=%d\n",
	       mode, outsize, pofs_out, buf_size - (pofs_out + outsize), clen, buf_size - clen);
	if (clen <= 0) return 1;
	int rref = LZ4_decompress_safe_generic((char *)csrc, (char *)ref, clen, outsize);
	printf("out-of-place C ref=%d match_plain=%d\n", rref, rref == (int)outsize && !memcmp(ref, plain, outsize));

	int src_off = buf_size - clen;
	memset(buf, 0xA5, buf_size);
	memcpy(buf + src_off, csrc, clen);

	int rc = LZ4_decompress_safe_generic((char *)(buf + src_off), (char *)(buf + pofs_out), clen, outsize);
	printf("C generic in-place: %d match_ref=%d", rc, rc == rref && !memcmp(buf + pofs_out, ref, rref > 0 ? rref : 0));
	if (rc == rref && rref > 0 && memcmp(buf + pofs_out, ref, rref))
		for (unsigned i = 0; i < outsize; i++) if (buf[pofs_out + i] != ref[i]) { printf(" first_diff_at=%u got=%02x want=%02x", i, buf[pofs_out+i], ref[i]); break; }
	printf("\n");

	memset(buf, 0xA5, buf_size);
	memcpy(buf + src_off, csrc, clen);
	int rh = LZ4_decompress_safe((char *)(buf + src_off), (char *)(buf + pofs_out), clen, outsize);
	printf("asm+C hybrid in-place: %d match_ref=%d", rh, rh == rref && !memcmp(buf + pofs_out, ref, rref > 0 ? rref : 0));
	if (rh == rref && rref > 0 && memcmp(buf + pofs_out, ref, rref))
		for (unsigned i = 0; i < outsize; i++) if (buf[pofs_out + i] != ref[i]) { printf(" first_diff_at=%u got=%02x want=%02x", i, buf[pofs_out+i], ref[i]); break; }
	printf("\n");

	free(plain); free(csrc); free(ref); munmap(base, maplen);
	return 0;
}
