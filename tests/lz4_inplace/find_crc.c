/* Read-only scan for a 4096-byte window with crc32_le == 0x9b976831. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include "lz4.h"

static uint32_t crc_tab[256];
static void crc_init(void)
{
	for (uint32_t i = 0; i < 256; i++) {
		uint32_t c = i;
		for (int k = 0; k < 8; k++)
			c = (c >> 1) ^ (0xedb88320U & (uint32_t)-(int32_t)(c & 1));
		crc_tab[i] = c;
	}
}
static uint32_t crc32_ieee(const uint8_t *p, size_t n)
{
	uint32_t c = ~0U;
	for (size_t i = 0; i < n; i++)
		c = crc_tab[(c ^ p[i]) & 0xff] ^ (c >> 8);
	return ~c;
}

int main(int argc, char **argv)
{
	const char *path = argc > 1 ? argv[1] : "/dev/block/dm-1";
	crc_init(); uint32_t want = argc > 2 ? (uint32_t)strtoul(argv[2], NULL, 0) : 0x9b976831U;
	int step = argc > 3 ? atoi(argv[3]) : 4096;
	int fd = open(path, O_RDONLY);
	if (fd < 0) { perror(path); return 1; }
	const size_t CH = 1 << 20, OV = 4096;
	uint8_t *chunk = malloc(CH + OV);
	uint8_t *out = malloc(8192);
	off_t filepos = 0;
	int found = 0;
	while (1) {
		ssize_t n = pread(fd, chunk, CH + OV, filepos);
		if (n < 4096) break;
		for (off_t o = 0; o + 4096 <= n; o += step) {
			uint32_t crc = crc32_ieee(chunk + o, 4096);
			if (crc != want) continue;
			off_t off = filepos + o;
			int r = LZ4_decompress_safe_generic((char *)(chunk + o), (char *)out, 4096, 5456);
			printf("MATCH off=%lld blk=%lld crc=0x%08x ref=%d\n",
			       (long long)off, (long long)(off / 4096), crc, r);
			if (r == 5456) {
				char fn[128];
				snprintf(fn, sizeof(fn), "/data/local/tmp/product_crc_block_%lld.bin", (long long)off);
				FILE *f = fopen(fn, "wb");
				fwrite(chunk + o, 1, 4096, f); fclose(f);
				found++;
			}
		}
		if ((size_t)n <= OV) break;
		filepos += n - OV;
	}
	printf("done scanned_to=%lld step=%d found=%d\n", (long long)filepos, step, found);
	free(chunk); free(out); close(fd);
	return found ? 0 : 1;
}
