/* Bridge to the real LZ4_decompress_generic from lib/lz4/lz4.c (pure-C build).
 * Object symbols are prefixed with "c_" at build time to avoid clashing with
 * the accelerated lz4.o used for the main harness.
 *
 * c_finish() mirrors the kernel's lz4_decompress_generic_resume(): upstream
 * v1.12.0's generic decoder always starts at ip/op, so resume from the asm's
 * saved pointers with the remaining sizes and lowPrefix at the original dest.
 */
#include "lz4.c"

ssize_t c_finish(const char *source, char *dest, const uint8_t *ip,
		 uint8_t *op, int srcSize, int outputSize, bool partial)
{
	int rem_in = (int)((const uint8_t *)source + srcSize - ip);
	int rem_out = (int)((uint8_t *)dest + outputSize - op);
	int ret;

	if (unlikely(rem_in < 0 || rem_out < 0))
		return -1;
	ret = LZ4_decompress_generic((const char *)ip, (char *)op, rem_in, rem_out,
				     partial ? partial_decode : decode_full_block,
				     noDict, (BYTE *)dest, NULL, 0,
				     complete_input, NULL);
	if (ret < 0)
		return ret;
	return ret + (int)(op - (uint8_t *)dest);
}
