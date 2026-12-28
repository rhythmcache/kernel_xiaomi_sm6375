/* Reproduce kernel failure on product block, both asm variants, exact geometry. */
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

static void load(const char *path, uint8_t *dst)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0) { perror(path); exit(1); }
	if (read(fd, dst, 4096) != 4096) { fprintf(stderr, "short read %s\n", path); exit(1); }
	close(fd);
}

static void test(const char *tag, const uint8_t *blk, const uint8_t *ref,
		 int outsize, int pofs_out)
{
	uint8_t *base;
	uint8_t *buf = guarded(8192, &base);
	int insize = 4096;
	printf("=== %s ===\n", tag);

	/* Reference out-of-place pure C */
	int rref = LZ4_decompress_safe_generic((char *)blk, (char *)ref, insize, outsize);
	printf("  ref out-of-place C: %d\n", rref);

	for (int v = 0; v < 2; v++) {
		for (int dip = 0; dip <= 1; dip++) {
			memset(buf, 0xA5, 8192);
			memcpy(buf + 4096, blk, 4096);
			uint8_t *dp = buf + pofs_out;
			const uint8_t *sp = buf + 4096;
			int ar = (v == 0 ? _lz4_decompress_asm : _lz4_decompress_asm_noprfm)(
				&dp, buf + pofs_out, buf + pofs_out + outsize - 128,
				&sp, buf + 4096 + insize - 128, dip);
			int cf = -999;
			if (ar == 0) cf = (int)c_c_finish((char *)(buf + 4096), (char *)(buf + pofs_out),
							  sp, dp, insize, outsize, false);
			int ok = (ar == 0 && cf == outsize && !memcmp(buf + pofs_out, ref, outsize));
			printf("  %-8s dip=%d asm=%d dst_off=%td src_off=%td C-finish=%d ok=%d\n",
			       v == 0 ? "asm" : "noprfm", dip, ar,
			       dp - (buf + pofs_out), sp - (buf + 4096), cf, ok);
		}
	}
	/* LZ4_decompress_safe (dispatch with auto-dip) */
	memset(buf, 0xA5, 8192);
	memcpy(buf + 4096, blk, 4096);
	int rh = LZ4_decompress_safe((char *)(buf + 4096), (char *)(buf + pofs_out), insize, outsize);
	printf("  LZ4_decompress_safe (plain C on this branch): %d ok=%d\n", rh,
	       rh == outsize && !memcmp(buf + pofs_out, ref, outsize));
	/* Pure C in-place (new kernel maptype == 3 path) */
	memset(buf, 0xA5, 8192);
	memcpy(buf + 4096, blk, 4096);
	int rc = LZ4_decompress_safe_generic((char *)(buf + 4096), (char *)(buf + pofs_out), insize, outsize);
	printf("  LZ4_decompress_safe_generic (C in-place, NEW kernel path): %d ok=%d\n", rc,
	       rc == outsize && !memcmp(buf + pofs_out, ref, outsize));
	munmap(base, 12288);
}

int main(int argc, char **argv)
{
	uint8_t *blk = malloc(4096), *ref = malloc(5456);
	const char *files[2] = {
		"/data/local/tmp/product_fail_38682.bin",
		"/data/local/tmp/system_ext_77414.bin"
	};
	const int osizes[2] = {5456, 4259};
	const int pofs[2] = {2674, 3855};
	if (argc > 1) files[0] = argv[1];
	for (int i = 0; i < 2; i++) {
		load(files[i], blk);
		test(files[i], blk, ref, osizes[i], pofs[i]);
	}
	free(blk); free(ref);
	return 0;
}
