/* Scan product EROFS image (read-only) for 4096-byte blocks that decode to
 * 5456 bytes out-of-place and fail/mismatch in-place with the asm decoder. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include "lz4.h"

extern int _lz4_decompress_asm(uint8_t **dst_ptr, uint8_t *dst_begin,
			       uint8_t *dst_end, const uint8_t **src_ptr,
			       const uint8_t *src_end, bool dip);
extern ssize_t c_c_finish(const char *source, char *dest, const uint8_t *ip,
			  uint8_t *op, int srcSize, int outputSize, bool partial);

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

int main(int argc, char **argv)
{
	const char *path = argc > 1 ? argv[1] : "/dev/block/dm-1";
	int fd = open(path, O_RDONLY);
	if (fd < 0) { perror(path); return 1; }
	crc_init();
	uint8_t *blk = malloc(4096), *ref = malloc(5456);
	uint8_t *base; uint8_t *buf = guarded(8192, &base);
	int candidates = 0, crc_hits = 0, asm_fails = 0, c_fails = 0;
	off_t size = lseek(fd, 0, SEEK_END);

	for (off_t off = 0; off + 4096 <= size; off += 4096) {
		if (pread(fd, blk, 4096, off) != 4096) break;
		int rref = LZ4_decompress_safe_generic((char *)blk, (char *)ref, 4096, 5456);
		if (rref != 5456) continue;
		uint32_t crc = crc32_ieee(blk, 4096);
		candidates++;
		if (crc == 0x9b976831U) {
			printf("CRC HIT off=%lld blk=%lld crc=0x%08x\n",
			       (long long)off, (long long)(off / 4096), crc);
			crc_hits++;
		}
		/* exact kernel geometry: dst=+0, pofs_out=2674, src=+4096, oend=8130 */
		memset(buf, 0xA5, 8192);
		memcpy(buf + 4096, blk, 4096);
		uint8_t *dp = buf + 2674;
		const uint8_t *sp = buf + 4096;
		int ar = _lz4_decompress_asm(&dp, buf + 2674, buf + 2674 + 5456 - 128,
					     &sp, buf + 4096 + 4096 - 128, true);
		int af = ar;
		if (ar == 0) af = (int)c_c_finish((char *)(buf + 4096), (char *)(buf + 2674),
						  sp, dp, 4096, 5456, false);
		int asm_ok = (af == 5456 && !memcmp(buf + 2674, ref, 5456));
		if (!asm_ok) {
			asm_fails++;
			printf("ASM FAIL off=%lld blk=%lld crc=0x%08x asm_ret=%d asm_c_finish=%d\n",
			       (long long)off, (long long)(off / 4096), crc, ar, af);
			memset(buf, 0xA5, 8192);
			memcpy(buf + 4096, blk, 4096);
			int cr = LZ4_decompress_safe_generic((char *)(buf + 4096),
							     (char *)(buf + 2674), 4096, 5456);
			int c_ok = (cr == 5456 && !memcmp(buf + 2674, ref, 5456));
			printf("   C in-place ret=%d ok=%d\n", cr, c_ok);
			if (!c_ok) c_fails++;
			char fn[128];
			snprintf(fn, sizeof(fn), "/data/local/tmp/product_fail_%lld.bin", (long long)(off/4096));
			FILE *f = fopen(fn, "wb"); fwrite(blk, 1, 4096, f); fclose(f);
			snprintf(fn, sizeof(fn), "/data/local/tmp/product_fail_%lld.ref", (long long)(off/4096));
			f = fopen(fn, "wb"); fwrite(ref, 1, 5456, f); fclose(f);
			if (asm_fails >= 5) break;
		}
	}
	printf("done candidates=%d crc_hits=%d asm_fails=%d c_fails=%d\n",
	       candidates, crc_hits, asm_fails, c_fails);
	free(blk); free(ref); munmap(base, 12288); close(fd);
	return 0;
}
