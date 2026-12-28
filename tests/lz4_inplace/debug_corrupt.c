#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "lz4.h"
extern int _lz4_decompress_asm(uint8_t **dst_ptr, uint8_t *dst_begin,
			       uint8_t *dst_end, const uint8_t **src_ptr,
			       const uint8_t *src_end, bool dip);
extern ssize_t c_c_finish(const char *source, char *dest, const uint8_t *ip,
			  uint8_t *op, int srcSize, int outputSize, bool partial);

int main(int argc, char **argv)
{
	const char *path = argc > 1 ? argv[1] : "/data/local/tmp/lz4_fail_corrupt.bin";
	int outsize = argc > 2 ? atoi(argv[2]) : 1208;
	int pofs_out = argc > 3 ? atoi(argv[3]) : 3387;
	int bsize = 8192;
	uint8_t *buf = mmap(NULL, bsize, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
	FILE *f = fopen(path, "rb");
	int clen = (int)fread(buf + (bsize - 880), 1, 880, f);
	fclose(f);
	printf("clen=%d outsize=%d pofs_out=%d\n", clen, outsize, pofs_out);
	/* reference pure C out of place */
	uint8_t *csrc = malloc(clen), *ref = malloc(outsize);
	memcpy(csrc, buf + bsize - clen, clen);
	int rref = LZ4_decompress_safe_generic((char *)csrc, (char *)ref, clen, outsize);
	printf("ref=%d\n", rref);
	for (int dip = 0; dip <= 1; dip++) {
		memset(buf, 0xa5, bsize);
		memcpy(buf + bsize - clen, csrc, clen);
		uint8_t *dp = buf + pofs_out;
		const uint8_t *sp = buf + bsize - clen;
		int r = _lz4_decompress_asm(&dp, buf + pofs_out,
			buf + pofs_out + outsize - LZ4_FAST_MARGIN,
			&sp, buf + bsize - LZ4_FAST_MARGIN, dip);
		printf("dip=%d asm=%d dp_off=%td sp_off=%td", dip, r,
		       dp - (buf + pofs_out), sp - (buf + bsize - clen));
		if (r == 0) {
			int cf = c_c_finish((char *)(buf + bsize - clen), (char *)(buf + pofs_out),
				sp, dp, clen, outsize, false);
			printf(" C-finish=%d", cf);
		}
		printf("\n");
	}
	return 0;
}
