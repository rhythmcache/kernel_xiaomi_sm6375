/* Targeted high-expansion in-place test: real product block + crafted
 * 4096-byte-input / 5456-byte-output streams (the class that broke dip).
 * Checks the NEW kernel path (pure C, maptype==3) and quantifies asm failures.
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

extern int _lz4_decompress_asm(uint8_t **dst_ptr, uint8_t *dst_begin,
			       uint8_t *dst_end, const uint8_t **src_ptr,
			       const uint8_t *src_end, bool dip);
extern int _lz4_decompress_asm_noprfm(uint8_t **dst_ptr, uint8_t *dst_begin,
				      uint8_t *dst_end, const uint8_t **src_ptr,
				      const uint8_t *src_end, bool dip);
extern ssize_t c_c_finish(const char *source, char *dest, const uint8_t *ip,
			  uint8_t *op, int srcSize, int outputSize, bool partial);

static uint64_t rs = 0x1234567890abcdefULL;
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

static uint64_t total = 0, c_fail = 0, asm_fail = 0;

static void check(const uint8_t *blk, int clen, int outsize, int pofs_out,
		  const char *tag, int check_asm)
{
	static uint8_t *base;
	static uint8_t *buf = NULL;
	if (!buf) buf = guarded(16384, &base);
	uint8_t *ref = malloc(outsize);
	int rref = LZ4_decompress_safe_generic((char *)blk, (char *)ref, clen, outsize);
	if (rref != outsize) { fprintf(stderr, "SKIP bad ref=%d %s\n", rref, tag); free(ref); return; }

	/* NEW kernel path: maptype == 3 uses pure C */
	memset(buf, 0xA5, 16384);
	memcpy(buf + 4096, blk, clen);
	int rc = LZ4_decompress_safe_generic((char *)(buf + 4096),
					     (char *)(buf + pofs_out), clen, outsize);
	if (rc != outsize || memcmp(buf + pofs_out, ref, outsize)) {
		fprintf(stderr, "FAIL[C in-place %s] rc=%d ref=%d\n", tag, rc, rref);
		c_fail++;
	}
	total++;

	if (check_asm) {
		for (int v = 0; v < 2; v++) {
			memset(buf, 0xA5, 16384);
			memcpy(buf + 4096, blk, clen);
			uint8_t *dp = buf + pofs_out;
			const uint8_t *sp = buf + 4096;
			int ar = (v ? _lz4_decompress_asm_noprfm : _lz4_decompress_asm)(
				&dp, buf + pofs_out, buf + pofs_out + outsize - 128,
				&sp, buf + 4096 + clen - 128, true);
			int cf = ar ? ar : (int)c_c_finish((char *)(buf + 4096),
				(char *)(buf + pofs_out), sp, dp, clen, outsize, false);
			if (ar != 0 || cf != outsize || memcmp(buf + pofs_out, ref, outsize))
				asm_fail++;
		}
	}
	free(ref);
}

int main(int argc, char **argv)
{
	int n_craft = argc > 1 ? atoi(argv[1]) : 2000;
	uint8_t *blk = malloc(8192);
	FILE *f = fopen("/data/local/tmp/product_fail_38682.bin", "rb");
	if (f) {
		if (fread(blk, 1, 4096, f) == 4096) {
			check(blk, 4096, 5456, 2674, "product_blk38682", 1);
			check(blk, 4096, 5456, 2674, "product_blk38682_noprfm", 0);
		}
		fclose(f);
	}
	f = fopen("/data/local/tmp/system_ext_77414.bin", "rb");
	if (f) {
		if (fread(blk, 1, 4096, f) == 4096)
			check(blk, 4096, 4259, 3855, "system_ext_blk77414", 1);
		fclose(f);
	}
	FILE *fp = fopen("/data/local/tmp/product_fail_38682.bin", "rb");
	if (!fp) { fprintf(stderr, "missing product block\n"); return 1; }
	uint8_t *base_blk = malloc(4096);
	if (fread(base_blk, 1, 4096, fp) != 4096) return 1;
	fclose(fp);
	int valid = 0;
	/* Mutate ML extension bytes of the real high-expansion product stream;
	 * each mutation stays a valid LZ4 stream (same structure, different
	 * match lengths), with outsize <= 8144 (margin >= 81 in 8192 buffer). */
	for (int i = 0; i < n_craft; i++) {
		memcpy(blk, base_blk, 4096);
		int nmut = 1 + (int)(rnd() % 40);
		for (int k = 0; k < nmut; k++) {
			int pos = 3 + (int)(rnd() % 4080);
			if (blk[pos - 3] == 0x0f && blk[pos - 1] == 0x02)
				blk[pos] = (uint8_t)(rnd() % 200);
		}
		int ref0 = LZ4_decompress_safe_generic((char *)blk, (char *)malloc(1), 4096, 1);
		(void)ref0;
		int outsize = 8144;
		uint8_t *tmp_ref = malloc(outsize);
		int rref = LZ4_decompress_safe_generic((char *)blk, (char *)tmp_ref, 4096, outsize);
		free(tmp_ref);
		if (rref <= 0 || rref > outsize) continue;
		/* rref == exact full decoded size only if < outsize (block decode
		 * requires last literals to reach oend); use outsize = rref */
		int max_pofs = 8192 - rref - 81;
		int pofs = (i & 1) ? max_pofs : (int)(rnd() % (max_pofs + 1));
		check(blk, 4096, rref, pofs, (i & 1) ? "high_exp_margin81" : "mutated_product_high_exp", (i < 200));
		valid++;
	}
	printf("crafted valid=%d\n", valid);
	printf("HIGH_EXPANSION total=%lu C_FAILS=%lu ASM_FAILS(of %d asm variants)=%lu\n",
	       total, c_fail, 200 * 2 + 4, asm_fail);
	return c_fail ? 1 : 0;
}
