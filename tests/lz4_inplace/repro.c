/* Repro harness: real kernel lz4.c + lz4armv8.S, minimal shims. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/mman.h>
#include "lz4.h"

#define PAGE_SIZE 4096
ssize_t c_c_finish(const char *source, char *dest, const uint8_t *ip,
		   uint8_t *op, int srcSize, int outputSize, bool partial);


extern int _lz4_decompress_asm(uint8_t **dst_ptr, uint8_t *dst_begin,
			       uint8_t *dst_end, const uint8_t **src_ptr,
			       const uint8_t *src_end, bool dip);
extern int _lz4_decompress_asm_noprfm(uint8_t **dst_ptr, uint8_t *dst_begin,
				      uint8_t *dst_end, const uint8_t **src_ptr,
				      const uint8_t *src_end, bool dip);

/* Allocate buffer with guard pages around it, using mmap. */
static uint8_t *guarded_alloc(size_t size, void **base, size_t *maplen)
{
	size_t pgsz = (size_t)sysconf(_SC_PAGESIZE);
	size_t data_pages = (size + pgsz - 1) / pgsz;
	*maplen = (data_pages + 2) * pgsz;
	uint8_t *p = mmap(NULL, *maplen, PROT_READ | PROT_WRITE,
			  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED) { perror("mmap"); exit(1); }
	if (mprotect(p, pgsz, PROT_NONE) || mprotect(p + pgsz + data_pages * pgsz, pgsz, PROT_NONE)) {
		perror("mprotect"); exit(1);
	}
	*base = p;
	return p + pgsz;
}

static void load_block(const char *path, uint64_t blk, uint8_t *dst, size_t len)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0) { perror(path); exit(1); }
	off_t off = (off_t)(blk * 4096);
	ssize_t n = pread(fd, dst, len, off);
	if (n != (ssize_t)len) { fprintf(stderr, "pread %lld got %zd\n", (long long)off, n); exit(1); }
	close(fd);
}

static void hex(const char *tag, const uint8_t *p, size_t n)
{
	printf("%s (%zu): ", tag, n);
	for (size_t i = 0; i < n && i < 32; i++) printf("%02x", p[i]);
	printf("\n");
}

int main(int argc, char **argv)
{
	const char *img = argc > 1 ? argv[1] : "/data/local/tmp/system_ext.erofs";
	uint64_t blk = argc > 2 ? strtoull(argv[2], NULL, 0) : 77414;
	unsigned int pofs_out = argc > 3 ? strtoul(argv[3], NULL, 0) : 3855;
	unsigned int outsize = argc > 4 ? strtoul(argv[4], NULL, 0) : 4259;
	unsigned int insize = argc > 5 ? strtoul(argv[5], NULL, 0) : 4096;
	unsigned int src_off = argc > 6 ? strtoul(argv[6], NULL, 0) : 4096;

	void *base; size_t maplen;
	uint8_t *buf = guarded_alloc(8192, &base, &maplen);

	/* Load compressed block into buffer at src_off, rest is deterministic pattern */
	memset(buf, 0xA5, 8192);
	load_block(img, blk, buf + src_off, insize);
	printf("image=%s blk=%llu pofs_out=%u outsize=%u insize=%u src_off=%u margin=%d\n",
	       img, (unsigned long long)blk, pofs_out, outsize, insize, src_off,
	       8192 - (pofs_out + outsize));
	hex("src", buf + src_off, 32);

	/* Snapshot pristine buffer (for out-of-place reference) */
	uint8_t *ref_src = malloc(insize);
	uint8_t *ref_out = malloc(outsize);
	memcpy(ref_src, buf + src_off, insize);
	int ref = LZ4_decompress_safe_generic((char *)ref_src, (char *)ref_out, insize, outsize);
	printf("reference (out-of-place generic): %d\n", ref);
	if (ref > 0) hex("ref_out", ref_out, 32);

	/* 1. Hybrid LZ4_decompress_safe (asm + C fallback), dip=false */
	memset(buf, 0xA5, 8192);
	memcpy(buf + src_off, ref_src, insize);
	int r1 = LZ4_decompress_safe((char *)(buf + src_off), (char *)(buf + pofs_out), insize, outsize);
	printf("LZ4_decompress_safe (asm+C, dip=false): %d", r1);
	if (r1 > 0) printf(" match_ref=%d", memcmp(buf + pofs_out, ref_out, r1) == 0);
	printf("\n");

	/* 2. Generic C only, in-place */
	memset(buf, 0xA5, 8192);
	memcpy(buf + src_off, ref_src, insize);
	int r2 = LZ4_decompress_safe_generic((char *)(buf + src_off), (char *)(buf + pofs_out), insize, outsize);
	printf("LZ4_decompress_safe_generic (C, in-place): %d", r2);
	if (r2 > 0) printf(" match_ref=%d", memcmp(buf + pofs_out, ref_out, r2) == 0);
	printf("\n");

	/* 3. Raw asm only, dip=false and dip=true */
	for (int dip = 0; dip <= 1; dip++) {
		memset(buf, 0xA5, 8192);
		memcpy(buf + src_off, ref_src, insize);
		uint8_t *dstp = buf + pofs_out;
		const uint8_t *srcp = buf + src_off;
		int r = _lz4_decompress_asm(&dstp, buf + pofs_out,
			buf + pofs_out + outsize - LZ4_FAST_MARGIN,
			&srcp, buf + src_off + insize - LZ4_FAST_MARGIN, dip);
		printf("raw asm dip=%d: %d dst_off=%td src_off=%td", dip, r,
		       dstp - (buf + pofs_out), srcp - (buf + src_off));
		if (r == 0) {
			/* finish with C fallback like LZ4_arm64_decompress_safe */
			int r3 = c_c_finish((char *)(buf + src_off), (char *)(buf + pofs_out),
				srcp, dstp, insize, outsize, false);
			printf(" -> C-finish=%d", r3);
			if (r3 > 0) printf(" match_ref=%d", memcmp(buf + pofs_out, ref_out, r3) == 0);
		}
		printf("\n");
	}
	free(ref_src); free(ref_out);
	munmap(base, maplen);
	return 0;
}
