/* Bridge to the real __LZ4_decompress_generic from lib/lz4/lz4.c (pure-C build).
 * Object symbols are prefixed with "c_" at build time to avoid clashing with
 * the accelerated lz4.o used for the main harness.
 */
#include "lz4.c"

ssize_t c_finish(const char *source, char *dest, const uint8_t *ip,
		 uint8_t *op, int srcSize, int outputSize, bool partial)
{
	return __LZ4_decompress_generic(source, dest, ip, op, srcSize,
					outputSize,
					partial ? partial_decode : decode_full_block,
					noDict, (BYTE *)dest, NULL, 0);
}
