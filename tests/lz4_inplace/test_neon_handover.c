/* Verify NEON asm + v1.12 C tail handover (crypto/zram geometry, disjoint buffers). */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include "lz4.h"

static uint64_t rs = 0x123456789abcdefULL;
static uint64_t rnd(void) { uint64_t x = rs; x ^= x<<13; x ^= x>>7; x ^= x<<17; return rs = x; }

static uint8_t *guarded(size_t size, uint8_t **base)
{
	size_t pgsz = 4096, n = (size + pgsz - 1) / pgsz;
	uint8_t *p = mmap(NULL, (n + 2) * pgsz, PROT_READ | PROT_WRITE,
			  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED) { perror("mmap"); exit(1); }
	mprotect(p, pgsz, PROT_NONE);
	mprotect(p + pgsz + n * pgsz, pgsz, PROT_NONE);
	*base = p; return p + pgsz;
}

int main(int argc, char **argv)
{
	int n = argc > 1 ? atoi(argv[1]) : 50000;
	uint8_t *db, *sb, *rb;
	uint8_t *dst = guarded(32768, &db);
	uint8_t *src = guarded(16384, &sb);
	uint8_t *ref = guarded(32768, &rb);
	uint8_t *plain = malloc(32768), *csrc = malloc(16384), *wrk = malloc(1 << 16);
	uint64_t total = 0, fails = 0;

	for (int i = 0; i < n; i++) {
		int os = 128 + (int)(rnd() % 32000);
		/* bias toward sizes near LZ4_FAST_MARGIN boundaries */
		if (i % 7 == 0) os = 128 + (int)(rnd() % 300);
		int mode = (int)(rnd() % 6);
		for (int j = 0; j < os; j++) {
			uint64_t x = rnd();
			switch (mode) {
			case 0: plain[j] = (uint8_t)(x % 4); break;
			case 1: plain[j] = (uint8_t)(x % 16); break;
			case 2: plain[j] = (uint8_t)(x & 0xff); break;
			case 3: plain[j] = (j >= 257) ? plain[j - 257] : (uint8_t)(x & 0xff); break;
			case 4: plain[j] = (j >= 103 && j % 103 < 90) ? plain[j - 103] : (uint8_t)(x & 0xff); break;
			default: plain[j] = (uint8_t)((j / 16) ^ (x % 8)); break;
			}
		}
		int clen = LZ4_compress_default((char *)plain, (char *)csrc, os, 16384, wrk);
		if (clen <= 0) continue;
		int rref = LZ4_decompress_safe_generic((char *)csrc, (char *)ref, clen, os);
		if (rref != os) continue;

		memset(dst, 0xA5, 32768);
		memcpy(src, csrc, clen);
		ssize_t rh = LZ4_arm64_decompress_safe(src, dst, clen, os, false);
		total++;
		if (rh != os || memcmp(dst, ref, os)) {
			fprintf(stderr, "FAIL[neon handover] i=%d ret=%zd ref=%d clen=%d os=%d\n",
				i, rh, rref, clen, os);
			fails++;
			if (fails >= 10) break;
		}
		/* Also exercise partial handover */
		if (i % 5 == 0 && os > 256) {
			int target = 128 + (int)(rnd() % (os - 128));
			int rp = LZ4_decompress_safe_partial_generic((char *)csrc, (char *)ref, clen, target, target);
			memset(dst, 0xA5, 32768);
			memcpy(src, csrc, clen);
			ssize_t rph = LZ4_arm64_decompress_safe_partial(src, dst, clen, target, false);
			total++;
			if (rp < 0 ? rph >= 0 : (rph != rp || memcmp(dst, ref, rp))) {
				fprintf(stderr, "FAIL[neon partial handover] i=%d ret=%zd ref=%d target=%d clen=%d os=%d\n",
					i, rph, rp, target, clen, os);
				fails++;
				if (fails >= 10) break;
			}
		}
	}
	printf("NEON_HANDOVER total=%lu FAILS=%lu\n", total, fails);
	free(plain); free(csrc); free(wrk);
	munmap(db, 40960); munmap(sb, 20480); munmap(rb, 40960);
	return fails ? 1 : 0;
}
