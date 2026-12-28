/* Investigate the margin=48 (pofs_out=3885) "success with WRONG data" report.
 * Part A: correct EROFS in-place layout (stream ends at buffer end), pure C.
 * Part B: misconfigured layout (stream starts at +4096, not at buffer end).
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "lz4.h"

#define BUF 8192
#define OUT_OFF 3885
#define OUT_SIZE 4259
#define MARGIN (BUF - OUT_OFF - OUT_SIZE) /* 48 */

static uint64_t rs = 0xabcdef0123456789ULL;
static uint64_t rnd(void) { uint64_t x = rs; x ^= x<<13; x ^= x>>7; x ^= x<<17; return rs = x; }

static uint8_t *guarded(void)
{
	size_t pgsz = 4096;
	uint8_t *p = mmap(NULL, 4 * pgsz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	mprotect(p, pgsz, PROT_NONE);
	mprotect(p + 3 * pgsz, pgsz, PROT_NONE);
	return p + pgsz;
}

int main(void)
{
	uint8_t *buf = guarded(), *plain = malloc(OUT_SIZE), *csrc = malloc(BUF);
	uint8_t *ref = malloc(OUT_SIZE), *wrk = malloc(1 << 16);
	int partA_ok = 0, partA_bad = 0, partB_wrong_success = 0, partB_fail = 0, partB_ok = 0;

	for (int trial = 0; trial < 20000; trial++) {
		int mode = trial % 4;
		for (unsigned i = 0; i < OUT_SIZE; i++) {
			uint64_t x = rnd();
			if (mode == 0) plain[i] = (uint8_t)(x % 16);
			else if (mode == 1) plain[i] = (uint8_t)(x % 64);
			else if (mode == 2) plain[i] = (i >= 257) ? plain[i - 257] : (uint8_t)(x & 0xff);
			else plain[i] = (i >= 103 && (i % 103) < 95) ? plain[i - 103] : (uint8_t)(x & 0xff);
		}
		int clen = LZ4_compress_default((char *)plain, (char *)csrc, OUT_SIZE, BUF, wrk);
		if (clen <= 0 || clen > BUF) continue;
		int rref = LZ4_decompress_safe_generic((char *)csrc, (char *)ref, clen, OUT_SIZE);
		if (rref != OUT_SIZE) continue;

		/* Part A: true EROFS layout: stream at end (8192 - clen), dst=3885 */
		memset(buf, 0xA5, BUF);
		memcpy(buf + BUF - clen, csrc, clen);
		int ra = LZ4_decompress_safe_generic((char *)(buf + BUF - clen),
						     (char *)(buf + OUT_OFF), clen, OUT_SIZE);
		if (ra == OUT_SIZE && !memcmp(buf + OUT_OFF, ref, OUT_SIZE)) partA_ok++;
		else partA_bad++;

		/* Part B: stream starts at +4096 (not at buffer end), clen passed */
		if (clen <= BUF - 4096) {
			memset(buf, 0xA5, BUF);
			memcpy(buf + 4096, csrc, clen);
			int rb = LZ4_decompress_safe_generic((char *)(buf + 4096),
							     (char *)(buf + OUT_OFF), clen, OUT_SIZE);
			if (rb == OUT_SIZE && memcmp(buf + OUT_OFF, ref, OUT_SIZE)) {
				if (partB_wrong_success == 0)
					printf("Part B wrong-data success: trial=%d mode=%d clen=%d rb=%d\n",
					       trial, mode, clen, rb);
				partB_wrong_success++;
			} else if (rb == OUT_SIZE) partB_ok++;
			else partB_fail++;
		}
	}
	printf("margin=%d: PartA (correct layout) ok=%d bad=%d | PartB (src=+4096) ok=%d fail=%d WRONG_SUCCESS=%d\n",
	       MARGIN, partA_ok, partA_bad, partB_ok, partB_fail, partB_wrong_success);
	return 0;
}
