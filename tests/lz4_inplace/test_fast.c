#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lz4.h"
int main(void) {
    char plain[8192], comp[8192], out[8192], wrk[1<<16];
    for (int i = 0; i < 8192; i++) plain[i] = (char)(i % 13);
    int cl = LZ4_compress_default(plain, comp, 8192, 8192, wrk);
    int r = LZ4_decompress_fast(comp, out, 8192);
    printf("LZ4_compress_default=%d LZ4_decompress_fast=%d match=%d\n",
           cl, r, r == cl && !memcmp(out, plain, 8192));
    return (cl <= 0 || r != cl || memcmp(out, plain, 8192)) ? 1 : 0;
}
