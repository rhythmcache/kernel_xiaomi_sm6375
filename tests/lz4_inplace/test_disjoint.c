/* Disjoint-buffer differential suite (zram / f2fs / squashfs / crypto geometry).
 * Uses real lz4.c + lz4armv8.S, guard pages, fixed seed.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include "lz4.h"
extern int c_LZ4_decompress_safe_partial_generic(const char *src, char *dst,
						 int compressedSize,
						 int targetOutputSize, int dstCapacity);

static uint64_t rs = 0x5eed123456789abcULL;
static uint64_t rnd(void) { uint64_t x = rs; x ^= x<<13; x ^= x>>7; x ^= x<<17; return rs = x; }

static uint8_t *guarded(size_t size, uint8_t **base, size_t *maplen)
{
	size_t pgsz = 4096, n = (size + pgsz - 1) / pgsz;
	*maplen = (n + 2) * pgsz;
	uint8_t *p = mmap(NULL, *maplen, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED) { perror("mmap"); exit(1); }
	mprotect(p, pgsz, PROT_NONE);
	mprotect(p + pgsz + n * pgsz, pgsz, PROT_NONE);
	*base = p; return p + pgsz;
}

int main(int argc, char **argv)
{
	int n_rand = argc > 1 ? atoi(argv[1]) : 200000;
	const char *img = argc > 2 ? argv[2] : "/data/local/tmp/system_ext.erofs";
	uint8_t *db, *sb, *rb; size_t dl, sl, rl;
	uint8_t *dst = guarded(32768, &db, &dl);
	uint8_t *src = guarded(16384, &sb, &sl);
	uint8_t *ref = guarded(32768, &rb, &rl);
	uint8_t *plain = malloc(32768), *csrc = malloc(16384), *wrk = malloc(1 << 16);
	uint64_t total = 0, fails = 0, skipped = 0;

	for (int i = 0; i < n_rand; i++) {
		int outsize = 128 + (int)(rnd() % 16000);
		int mode = (int)(rnd() % 6);
		for (int j = 0; j < outsize; j++) {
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
		int corrupt = (i % 11 == 0);
		int clen = LZ4_compress_default((char *)plain, (char *)csrc, outsize, 16384, wrk);
		if (clen <= 128) { skipped++; continue; }
		if (corrupt) csrc[rnd() % clen] ^= (uint8_t)(1u << (rnd() % 8));
		int rref = LZ4_decompress_safe_generic((char *)csrc, (char *)ref, clen, outsize);
		memset(dst, 0xA5, 32768);
		memcpy(src, csrc, clen);
		int rc = ((i & 1) ? LZ4_arm64_decompress_safe(src, dst, clen, outsize, false)
				  : LZ4_decompress_safe((char *)src, (char *)dst, clen, outsize));
		total++;
		if (corrupt) {
			if (rc >= outsize && (rc != rref || memcmp(dst, ref, rref))) {
				fprintf(stderr, "FAIL[disjoint corrupt] rc=%d rref=%d clen=%d outsize=%d\n",
					rc, rref, clen, outsize);
				fails++;
			}
		} else if (rc != rref || (rc > 0 && memcmp(dst, ref, rc))) {
			fprintf(stderr, "FAIL[disjoint] rc=%d rref=%d clen=%d outsize=%d\n",
				rc, rref, clen, outsize);
			fails++;
		}
		/* check prefix/suffix canaries */
		for (int j = 0; j < 64; j++)
			if (dst[32768 - 64 + j] != 0xA5) { fprintf(stderr, "FAIL[suffix canary]\n"); fails++; break; }
		if (fails >= 10) break;
	}

	/* Partial decode disjoint */
	for (int i = 0; i < 20000 && fails < 10; i++) {
		int outsize = 256 + (int)(rnd() % 8000);
		for (int j = 0; j < outsize; j++) plain[j] = (uint8_t)(rnd() % 12);
		int clen = LZ4_compress_default((char *)plain, (char *)csrc, outsize, 16384, wrk);
		if (clen <= 128) continue;
		int target = 64 + (int)(rnd() % (outsize - 64));
		int rref = c_LZ4_decompress_safe_partial_generic((char *)csrc, (char *)ref, clen, target, outsize);
		memset(dst, 0xA5, 32768);
		memcpy(src, csrc, clen);
		int rc = LZ4_decompress_safe_partial((char *)src, (char *)dst, clen, target, outsize);
		total++;
		if (rref < 0 ? rc >= 0 : (rc < rref || memcmp(dst, ref, rref))) {
			fprintf(stderr, "FAIL[disjoint partial] rc=%d rref=%d target=%d clen=%d outsize=%d\n",
				rc, rref, target, clen, outsize);
			fails++;
		}
	}

	/* Real image blocks disjoint */
	int fd = open(img, O_RDONLY);
	if (fd >= 0) {
		int cnt = 0;
		for (long long blk = 77400; blk < 80000 && cnt < 50; blk++) {
			uint8_t block[4096];
			if (pread(fd, block, 4096, blk * 4096) != 4096) break;
			unsigned z = 0; while (z < 4096 && block[z] == 0) z++;
			if (z >= 4096) continue;
			int clen = 4096 - z;
			int rref = LZ4_decompress_safe_generic((char *)(block + z), (char *)ref, clen, 16384);
			if (rref <= 128) continue;
			memcpy(src, block + z, clen);
			memset(dst, 0xA5, 32768);
			int rc = LZ4_decompress_safe((char *)src, (char *)dst, clen, rref);
			total++;
			if (rc != rref || memcmp(dst, ref, rref)) {
				fprintf(stderr, "FAIL[disjoint real blk=%lld] rc=%d rref=%d\n", blk, rc, rref);
				fails++;
			}
			cnt++;
		}
		close(fd);
		printf("real blocks: %d\n", cnt);
	}
	printf("DISJOINT TOTAL=%lu FAILS=%lu SKIPPED=%lu\n", total, fails, skipped);
	free(plain); free(csrc); free(wrk);
	munmap(db, dl); munmap(sb, sl); munmap(rb, rl);
	return fails ? 1 : 0;
}
