/* Benchmark copy-workaround vs fixed in-place on real EROFS compressed blocks.
 * Geometry matches the reported failure: 8192-byte output buffer,
 * dst=+3855, outsize=4259, compressed stream ends at +8192.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>
#include "lz4.h"

#define OUT_OFF 3855
#define OUT_SIZE 4259
#define BUF_SIZE 8192
#define NITER 20000

static uint32_t crc32_hw(const uint8_t *p, size_t n)
{
	uint32_t c = 0xffffffffU;
	for (size_t i = 0; i < n; i++)
		asm volatile("crc32cb %w0, %w0, %w1" : "+r"(c) : "r"((uint32_t)p[i]));
	return ~c;
}

static double now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}

int main(int argc, char **argv)
{
	const char *blocks = argc > 1 ? argv[1] : "blocks_4259.bin";
	const char *img = argc > 2 ? argv[2] : "/data/local/tmp/system_ext.erofs";
	FILE *f = fopen(blocks, "rb");
	if (!f) { perror(blocks); return 1; }
	uint64_t *offs = malloc(sizeof(uint64_t) * 1024);
	size_t n = fread(offs, 8, 1024, f);
	fclose(f);
	if (!n) { fprintf(stderr, "no blocks\n"); return 1; }

	uint8_t (*blks)[4096] = calloc(n, 4096);
	int *clens = calloc(n, sizeof(int));
	int fd = open(img, O_RDONLY);
	for (size_t i = 0; i < n; i++) {
		if (pread(fd, blks[i], 4096, (off_t)offs[i]) != 4096) return 1;
		unsigned z = 0; while (z < 4096 && blks[i][z] == 0) z++;
		clens[i] = (int)(4096 - z);
	}
	close(fd);

	uint8_t *buf = malloc(BUF_SIZE + 8192);
	uint8_t *bounce = malloc(4096);
	uint8_t *diag_in = malloc(4096);
	uint8_t *diag_out = malloc(8192);
	uint8_t *ref = malloc(8192);
	volatile uint64_t sink = 0;

	const char *names[] = {"copy", "inplace_fixed", "inplace_C", "copy+diag", "inplace_fixed+diag"};
	for (int mode = 0; mode < 5; mode++) {
		double best = 1e18, sum = 0;
		int runs = 5;
		for (int r = 0; r < runs; r++) {
			/* warmup */
			for (int i = 0; i < 2000; i++) {
				size_t k = (size_t)(i % n);
				int clen = clens[k];
				memset(buf, 0xA5, BUF_SIZE);
				uint8_t *src = buf + BUF_SIZE - clen;
				memcpy(src, blks[k] + (4096 - clen), clen);
				if (mode == 0 || mode == 3) memcpy(bounce, src, clen);
				int ret = (mode == 2)
					? LZ4_decompress_safe_generic((char *)src, (char *)(buf + OUT_OFF), clen, OUT_SIZE)
					: LZ4_decompress_safe((char *)(mode == 0 || mode == 3 ? bounce : src),
							      (char *)(buf + OUT_OFF), clen, OUT_SIZE);
				if (ret != OUT_SIZE) { fprintf(stderr, "mode %d decode failed %d\n", mode, ret); return 1; }
				if (mode >= 3) {
					memcpy(diag_in, src, clen);
					sink += crc32_hw(diag_in, clen);
				}
			}
			double t0 = now_ns();
			for (int i = 0; i < NITER; i++) {
				size_t k = (size_t)(i % n);
				int clen = clens[k];
				/* common EROFS page-cache fill */
				memset(buf, 0xA5, BUF_SIZE);
				uint8_t *src = buf + BUF_SIZE - clen;
				memcpy(src, blks[k] + (4096 - clen), clen);
				if (mode == 0 || mode == 3)
					memcpy(bounce, src, clen); /* the workaround's extra copy */
				int ret = (mode == 2)
					? LZ4_decompress_safe_generic((char *)src, (char *)(buf + OUT_OFF), clen, OUT_SIZE)
					: LZ4_decompress_safe((char *)(mode == 0 || mode == 3 ? bounce : src),
							      (char *)(buf + OUT_OFF), clen, OUT_SIZE);
				if (ret != OUT_SIZE) { fprintf(stderr, "mode %d decode failed %d\n", mode, ret); return 1; }
				if (mode >= 3) {
					memcpy(diag_in, src, clen);
					sink += crc32_hw(diag_in, clen);
				}
			}
			double dt = now_ns() - t0;
			double ns = dt / NITER;
			sum += ns;
			if (ns < best) best = ns;
		}
		printf("%-18s avg=%7.1f ns/call best=%7.1f ns/call  %6.1f MB/s (out)\n",
		       names[mode], sum / runs, best, (double)OUT_SIZE / (sum / runs) * 1000.0);
	}
	(void)diag_out; (void)ref;
	printf("sink=%lu blocks=%zu\n", (unsigned long)sink, n);
	return 0;
}
