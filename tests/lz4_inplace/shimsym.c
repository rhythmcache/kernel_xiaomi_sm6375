/* libc aliases for llvm-objcopy --prefix-symbols=c_ on lz4_cbridge.o */
#include <string.h>
void *c_memcpy(void *d, const void *s, size_t n) { return memcpy(d, s, n); }
void *c_memset(void *d, int c, size_t n) { return memset(d, c, n); }
void *c_memmove(void *d, const void *s, size_t n) { return memmove(d, s, n); }
