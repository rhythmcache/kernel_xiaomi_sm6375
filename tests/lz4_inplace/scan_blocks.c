#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include "lz4.h"
int main(int argc, char **argv)
{
	const char *img = argv[1];
	long long start = atoll(argv[2]), end = atoll(argv[3]);
	int fd = open(img, O_RDONLY);
	uint8_t blk[4096], out[8192];
	FILE *f = fopen("blocks_4259.bin", "wb");
	int n = 0;
	for (long long b = start; b < end; b++) {
		if (pread(fd, blk, 4096, b * 4096) != 4096) break;
		unsigned z = 0; while (z < 4096 && blk[z] == 0) z++;
		if (z >= 4096) continue;
		int r = LZ4_decompress_safe_generic((char *)(blk + z), (char *)out, 4096 - z, 4259);
		if (r == 4259) {
			uint64_t off = (uint64_t)b * 4096;
			fwrite(&off, 8, 1, f);
			n++;
			if (n >= 400) break;
		}
	}
	fclose(f); close(fd);
	printf("found %d blocks with outsize=4259\n", n);
	return 0;
}
