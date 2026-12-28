/*
 * Comprehensive differential test harness for LZ4 in-place decompression.
 * Uses the real kernel lib/lz4/lz4.c + lz4armv8.S compiled with kernel flags.
 *
 * Candidate decoders are compared against out-of-place pure-C reference.
 * Buffers are surrounded by PROT_NONE guard pages; prefix before dst is checked.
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

#ifdef NO_CBRIDGE
static const int variants[] = {0, 3};
#define NVAR 2
#define c_LZ4_compress_default LZ4_compress_default
#define c_LZ4_decompress_safe_generic LZ4_decompress_safe_generic
#define c_LZ4_decompress_safe_partial_generic LZ4_decompress_safe_partial_generic
#else
static const int variants[] = {0, 1, 2, 3};
#define NVAR 4
#endif

#define MAX_BUF 16384
#define CANARY 0xA5

static uint64_t rs;
static void seed(uint64_t s) { rs = s ? s : 1; }
static uint64_t rnd(void)
{
	uint64_t x = rs;
	x ^= x << 13; x ^= x >> 7; x ^= x << 17;
	return rs = x;
}

#ifndef NO_CBRIDGE
extern ssize_t c_c_finish(const char *source, char *dest, const uint8_t *ip,
			  uint8_t *op, int srcSize, int outputSize, bool partial);
#endif
extern int c_LZ4_compress_default(const char *src, char *dst, int srcSize,
				  int dstCapacity, void *wrkmem);
extern int c_LZ4_decompress_safe_generic(const char *src, char *dst,
					 int compressedSize, int maxDecompressedSize);
extern int c_LZ4_decompress_safe_partial_generic(const char *src, char *dst,
						 int compressedSize,
						 int targetOutputSize, int dstCapacity);
extern int _lz4_decompress_asm(uint8_t **dst_ptr, uint8_t *dst_begin,
			       uint8_t *dst_end, const uint8_t **src_ptr,
			       const uint8_t *src_end, bool dip);
extern int _lz4_decompress_asm_noprfm(uint8_t **dst_ptr, uint8_t *dst_begin,
				      uint8_t *dst_end, const uint8_t **src_ptr,
				      const uint8_t *src_end, bool dip);

struct buf {
	uint8_t *base;
	size_t maplen;
	uint8_t *data;
	size_t size;
};
static struct buf mkbuf(size_t size)
{
	struct buf b;
	size_t pgsz = (size_t)sysconf(_SC_PAGESIZE);
	size_t n = (size + pgsz - 1) / pgsz;
	b.size = n * pgsz;
	b.maplen = (n + 2) * pgsz;
	b.base = mmap(NULL, b.maplen, PROT_READ | PROT_WRITE,
		      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (b.base == MAP_FAILED) { perror("mmap"); exit(1); }
	if (mprotect(b.base, pgsz, PROT_NONE) ||
	    mprotect(b.base + pgsz + b.size, pgsz, PROT_NONE)) { perror("mprotect"); exit(1); }
	b.data = b.base + pgsz;
	return b;
}

static uint64_t total = 0, fails = 0, skipped = 0, corrupt_reject_diff = 0;
static struct buf *gbuf;
static void fail(const char *what, int cand, int ref, unsigned pofs_out,
		 unsigned clen, unsigned outsize, unsigned margin,
		 const uint8_t *buf, const uint8_t *refout, int variant)
{
	if (fails == 1) {
		char fn[128];
		snprintf(fn, sizeof(fn), "/data/local/tmp/lz4_fail_%s.bin", what);
		FILE *f = fopen(fn, "wb");
		if (f) { fwrite(buf + (gbuf->size - clen), 1, clen, f); fclose(f); }
		snprintf(fn, sizeof(fn), "/data/local/tmp/lz4_fail_%s.ref", what);
		f = fopen(fn, "wb");
		if (f && refout) { fwrite(refout, 1, (size_t)(ref > 0 ? ref : 0), f); fclose(f); }
	}
	if (fails >= 20) return;
	fprintf(stderr, "FAIL[%s] cand=%d ref=%d pofs_out=%u clen=%u outsize=%u margin=%u variant=%d\n",
		what, cand, ref, pofs_out, clen, outsize, margin, variant);
	if (cand >= 0 && ref >= 0 && refout) {
		int n = cand < ref ? cand : ref;
		for (int i = 0; i < n; i++)
			if (buf[pofs_out + i] != refout[i]) {
				fprintf(stderr, "  first_diff=%d got=%02x want=%02x\n",
					i, buf[pofs_out + i], refout[i]);
				break;
			}
	}
	fails++;
}

/* Candidates:
 * 0 = LZ4_decompress_safe (dispatch + auto-dip fix)
 * 1 = _lz4_decompress_asm (prfm, dip=true) + C finish
 * 2 = _lz4_decompress_asm_noprfm (dip=true) + C finish
 * 3 = LZ4_decompress_safe_generic (pure C)
 * 4 = raw asm with dip=false + C finish (negative control: reproduces bug)
 */
static int run_candidate(int variant, uint8_t *buf, unsigned src_off,
			 unsigned pofs_out, unsigned clen, unsigned outsize,
			 bool partial, int target)
{
	uint8_t *dst = buf + pofs_out;
	const uint8_t *src = buf + src_off;
	if (!partial) {
		switch (variant) {
		case 0: return LZ4_decompress_safe((char *)src, (char *)dst, clen, outsize);
		case 1: case 2: case 4: {
#ifndef NO_CBRIDGE
			uint8_t *dp = dst;
			const uint8_t *sp = src;
			int r = (variant == 1 ? _lz4_decompress_asm :
				 variant == 2 ? _lz4_decompress_asm_noprfm :
				 _lz4_decompress_asm)(
				&dp, dst, dst + outsize - LZ4_FAST_MARGIN,
				&sp, src + clen - LZ4_FAST_MARGIN,
				variant != 4);
			if (r) return -EIO;
			return (int)c_c_finish((char *)src, (char *)dst, sp, dp,
					       clen, outsize, false);
#endif
			return -999;
		}
		case 3: return LZ4_decompress_safe_generic((char *)src, (char *)dst, clen, outsize);
		}
	} else {
		switch (variant) {
		case 0: return LZ4_decompress_safe_partial((char *)src, (char *)dst,
							   clen, target, outsize);
		case 1: case 2: case 4: {
#ifndef NO_CBRIDGE
			uint8_t *dp = dst;
			const uint8_t *sp = src;
			int r = (variant == 1 ? _lz4_decompress_asm :
				 variant == 2 ? _lz4_decompress_asm_noprfm :
				 _lz4_decompress_asm)(
				&dp, dst, dst + outsize - LZ4_FAST_MARGIN,
				&sp, src + clen - LZ4_FAST_MARGIN,
				variant != 4);
			if (r) return -EIO;
			return (int)c_c_finish((char *)src, (char *)dst, sp, dp,
					       clen, outsize, true);
#endif
			return -999;
		}
		case 3: return c_LZ4_decompress_safe_partial_generic((char *)src, (char *)dst,
								   clen, target, outsize);
		}
	}
	return -999;
}

/* Core differential check for one compressed stream.
 * csrc[0..clen) is compressed data; refout[0..outsize) is out-of-place reference.
 * Returns 0 on pass, 1 on fail. */
static int check_one(struct buf *b, uint8_t *csrc, unsigned clen,
		     uint8_t *refout, int rref, unsigned pofs_out,
		     unsigned outsize, int variant, bool partial, int target,
		     bool corrupt, const char *tag)
{
	unsigned margin = b->size - (pofs_out + outsize);
	unsigned src_off = b->size - clen;
	int rc;

	memset(b->data, CANARY, b->size);
	memcpy(b->data + src_off, csrc, clen);
	rc = run_candidate(variant, b->data, src_off, pofs_out, clen, outsize, partial, target);

	if (partial) {
		if (rref < 0) {
			if (rc >= 0)
				fail(tag, rc, rref, pofs_out, clen, outsize, margin,
				     b->data, refout, variant);
		} else {
			int n = rc < rref ? rc : rref;
			if (rc < 0 || (!corrupt && n < target) ||
			    (n > 0 && memcmp(b->data + pofs_out, refout, n)))
				fail(tag, rc, rref, pofs_out, clen, outsize, margin,
				     b->data, refout, variant);
		}
	} else if (corrupt) {
		/* On malformed input, neither implementation may produce a
		 * full-length wrong-data success.  asm is allowed to reject
		 * streams that pure C accepts (stricter offset/limit checks). */
		if (rc < 0 && rref >= (int)outsize)
			corrupt_reject_diff++;
		if (rc >= (int)outsize &&
		    (rref != rc || memcmp(b->data + pofs_out, refout, rref)))
			fail(tag, rc, rref, pofs_out, clen, outsize, margin,
			     b->data, refout, variant);
	} else {
		if (rref < 0) {
			if (rc >= 0)
				fail(tag, rc, rref, pofs_out, clen, outsize, margin,
				     b->data, refout, variant);
		} else if (rc != rref || memcmp(b->data + pofs_out, refout, rref)) {
			fail(tag, rc, rref, pofs_out, clen, outsize, margin,
			     b->data, refout, variant);
		}
	}
	/* Verify nothing before dst was written */
	for (unsigned i = 0; i < pofs_out; i++)
		if (b->data[i] != CANARY) {
			fprintf(stderr, "PREFIX_CORRUPT[%s] at %u pofs_out=%u clen=%u outsize=%u variant=%d\n",
				tag, i, pofs_out, clen, outsize, variant);
			fails++;
			break;
		}
	total++;
	return fails > 0;
}

static uint8_t *csrc = NULL, *plain = NULL, *refout = NULL, *wrkmem = NULL;
static struct buf b;

/* Generate random compressible plaintext, compress it, run all variants */
static void random_case(unsigned outsize, unsigned max_clen, unsigned pofs_out,
			int variant, bool partial, int target, int compress_mode)
{
	unsigned long long lim = outsize;
	for (unsigned i = 0; i < outsize; i++) {
		uint64_t x = rnd();
		switch (compress_mode % 6) {
		case 0: plain[i] = (uint8_t)(x % 4); break;
		case 1: plain[i] = (uint8_t)(x % 16); break;
		case 2: plain[i] = (uint8_t)(x & 0xff); break;
		case 3: plain[i] = (i >= 257) ? plain[i - 257] : (uint8_t)(x & 0xff); break;
		case 4: plain[i] = (i >= 103 && (i % 103) < 90) ? plain[i - 103] : (uint8_t)(x & 0xff); break;
		default: plain[i] = (uint8_t)((i / 16) ^ (x % 8)); break;
		}
	}
	(void)lim;
	int clen = c_LZ4_compress_default((char *)plain, (char *)csrc, outsize,
					  max_clen, wrkmem);
	if (clen <= 0) { skipped++; return; }
	int rref = partial ? c_LZ4_decompress_safe_partial_generic((char *)csrc, (char *)refout,
								  clen, target, outsize)
			   : c_LZ4_decompress_safe_generic((char *)csrc, (char *)refout, clen, outsize);
	if (rref != (int)outsize && !partial) { skipped++; return; }
	/* EROFS never combines inplace_io with partial_decoding; partial cases
	 * use disjoint buffers (output ends before compressed input starts). */
	if (partial) {
		unsigned limit = b.size - clen - outsize;
		if (limit < 48) { skipped++; return; }
		pofs_out = (unsigned)(rnd() % (limit + 1));
	}
	check_one(&b, csrc, clen, refout, rref, pofs_out, outsize, variant,
		  partial, target, false, "random");
}

/* Crafted valid LZ4 stream emitter */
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
	unsigned long long n_random = argc > 1 ? strtoull(argv[1], NULL, 0) : 1000000;
	const char *img = argc > 2 ? argv[2] : "/data/local/tmp/system_ext.erofs";
	int use_image = argc > 3 ? atoi(argv[3]) : 1;
	int buf_size = argc > 4 ? atoi(argv[4]) : 8192;

	seed(0x5eed123456789abcULL);
	b = mkbuf(buf_size);
	gbuf = &b;
	csrc = malloc(MAX_BUF + 1024);
	plain = malloc(MAX_BUF);
	refout = malloc(MAX_BUF);
	wrkmem = malloc(1 << 16);

	/* 0. Negative control: exact repro blk=77414 with dip=false must fail */
	if (use_image) {
		int fd = open(img, O_RDONLY);
		if (fd >= 0) {
			unsigned char blkbuf[4096];
			if (pread(fd, blkbuf, 4096, (off_t)77414ULL * 4096) == 4096) {
				int rref = c_LZ4_decompress_safe_generic((char *)blkbuf, (char *)refout, 4096, 4259);
				printf("real blk77414 ref=%d\n", rref);
				if (rref == 4259) {
					memset(b.data, CANARY, b.size);
					memcpy(b.data + 4096, blkbuf, 4096);
					memset(b.data, CANARY, b.size);
					memcpy(b.data + 4096, blkbuf, 4096);
#ifndef NO_CBRIDGE
					int old = run_candidate(4, b.data, 4096, 3855, 4096, 4259, false, 0);
					memset(b.data, CANARY, b.size);
					memcpy(b.data + 4096, blkbuf, 4096);
					int fixed = run_candidate(0, b.data, 4096, 3855, 4096, 4259, false, 0);
					printf("negative control dip=false: %d, fixed: %d\n", old, fixed);
					if (old != -3359 || fixed != 4259) {
						fprintf(stderr, "ERROR: negative control did not reproduce\n");
						fails++;
					}
#endif
				}
			}
			/* 1. Real image blocks, sweep all output offsets with margin >= 48 */
			if (buf_size == 8192) {
				unsigned long long rcnt = 0;
				static const unsigned targets[] = {4259, 4096, 8192, 12288};
				for (unsigned long long blk = 77400; blk < 77400 + 500; blk++) {
					if (pread(fd, blkbuf, 4096, (off_t)blk * 4096) != 4096) break;
					/* skip leading zeros (EROFS 0padding) */
					unsigned z = 0;
					while (z < 4096 && blkbuf[z] == 0) z++;
					if (z >= 4096) continue;
					int clen = 4096 - z;
					for (unsigned ti = 0; ti < 4; ti++) {
						int cap = (int)targets[ti];
						int rref = c_LZ4_decompress_safe_generic((char *)(blkbuf + z),
											 (char *)refout, clen, cap);
						if (rref <= 128 || rref > cap || rref > (int)b.size - 48) continue;
						unsigned os = (unsigned)rref;
						/* all output page offsets & all margins >= 48 */
						for (unsigned pofs = 0; pofs + os + 48 <= b.size; pofs += 17)
							for (int vi = 0; vi < NVAR; vi++) { int v = variants[vi];
								check_one(&b, blkbuf + z, clen, refout, rref,
									  pofs, os, v, false, 0, false, "real_block");
							}
						rcnt++;
					}
					if (rcnt >= 40) break;
				}
				printf("real image block streams tested: %llu\n", rcnt);
			}
			close(fd);
		}
	}

	/* 2. Random valid streams, all variants, margins >= 48, all output offsets */
	for (unsigned long long i = 0; i < n_random; i++) {
		unsigned outsize = 128 + (unsigned)(rnd() % (buf_size / 2 - 128 - 48));
		unsigned max_clen = buf_size / 2;
		unsigned max_pofs = buf_size - outsize - 48;
		unsigned pofs_out = (unsigned)(rnd() % (max_pofs + 1));
		int variant = variants[i % NVAR];
		bool partial = (i % 17 == 0);
		int target = partial ? (int)(64 + (rnd() % (outsize - 64))) : (int)outsize;
		random_case(outsize, max_clen, pofs_out, variant, partial, target,
			    (int)(rnd() % 6));
		if (fails >= 20) break;
	}

	/* 3. Crafted streams: exhaustive LL/ML extension lengths, offsets 1..31,
	 *    offset==ml, offset>ml, near-margin boundary cases */
	for (int ll_mode = 0; ll_mode < 4 && fails < 20; ll_mode++) {
		for (int ml_mode = 0; ml_mode < 4 && fails < 20; ml_mode++) {
			for (int off = 1; off <= 32 && fails < 20; off++) {
				int ip = 0, op = 0;
				int ll = ll_mode == 0 ? 0 : ll_mode == 1 ? 14 : ll_mode == 2 ? 270 : 1010;
				int ml = ml_mode == 0 ? 4 : ml_mode == 1 ? 18 : ml_mode == 2 ? 274 : 1030;
				emit_seq(csrc, &ip, &op, 8, 4, 1, 0); /* seed history */
				emit_seq(csrc, &ip, &op, ll, ml, off, 0);
				int tail = 600 - op;
				if (tail < 5) tail = 5;
				emit_seq(csrc, &ip, &op, tail, 0, 0, 1);
				int clen = ip, outsize = op;
				if (clen > MAX_BUF || outsize > buf_size - 48 || outsize > MAX_BUF) continue;
				int rref = c_LZ4_decompress_safe_generic((char *)csrc, (char *)refout, clen, outsize);
				if (rref != outsize) continue;
				for (unsigned pofs = 0; pofs + outsize + 48 <= (unsigned)buf_size; pofs += 13)
					for (int vi = 0; vi < NVAR; vi++) { int v = variants[vi];
						check_one(&b, csrc, clen, refout, rref, pofs,
							  outsize, v, false, 0, false, "crafted_ext");
					}
			}
		}
	}

	/* 4. Margin sweep: exact margins 48..200 and all pofs_out 0..4095 (step 1 for
	 *    margin=48, step 17 otherwise) on a real/high-ratio stream */
	if (buf_size == 8192) {
		int fd = open(img, O_RDONLY);
		if (fd >= 0) {
			unsigned char blkbuf[4096];
			if (pread(fd, blkbuf, 4096, (off_t)77414ULL * 4096) == 4096) {
				int rref = c_LZ4_decompress_safe_generic((char *)blkbuf, (char *)refout, 4096, 4259);
				if (rref == 4259) {
					for (unsigned pofs = 0; pofs + 4259 + 48 <= 8192; pofs++)
						for (int vi = 0; vi < NVAR; vi++) { int v = variants[vi];
							check_one(&b, blkbuf, 4096, refout, rref,
								  pofs, 4259, v, false, 0, false, "all_offsets_m48");
						}
					for (unsigned margin = 48; margin <= 512; margin++) {
						unsigned pofs = 8192 - 4259 - margin;
						for (int vi = 0; vi < NVAR; vi++) { int v = variants[vi];
							check_one(&b, blkbuf, 4096, refout, rref,
								  pofs, 4259, v, false, 0, false, "margin_sweep");
						}
					}
				}
			}
			close(fd);
		}
	}

	/* 5. Corrupt input: flip bytes in valid streams, check no crash/OOB and
	 *    consistent accept/reject with reference */
	for (unsigned long long i = 0; i < 200000 && fails < 20; i++) {
		unsigned outsize = 256 + (unsigned)(rnd() % 3000);
		int clen = c_LZ4_compress_default((char *)plain, (char *)csrc, outsize,
						  2100, wrkmem);
		if (clen <= 0) continue;
		/* corrupt 1..4 bytes */
		int nerr = 1 + (int)(rnd() % 4);
		for (int k = 0; k < nerr; k++)
			csrc[rnd() % clen] ^= (uint8_t)(1u << (rnd() % 8));
		int rref = c_LZ4_decompress_safe_generic((char *)csrc, (char *)refout, clen, outsize);
		unsigned pofs_out = (unsigned)(rnd() % (b.size - outsize - 48));
		for (int vi = 0; vi < NVAR; vi++) { int v = variants[vi];
			check_one(&b, csrc, clen, refout, rref, pofs_out, outsize, v,
				  false, 0, true, "corrupt");
		}
	}

	printf("TOTAL=%lu FAILS=%lu SKIPPED=%lu CORRUPT_ASM_STRICTER=%lu\n",
	       total, fails, skipped, corrupt_reject_diff);
	free(csrc); free(plain); free(refout); free(wrkmem);
	munmap(b.base, b.maplen);
	return fails ? 1 : 0;
}
