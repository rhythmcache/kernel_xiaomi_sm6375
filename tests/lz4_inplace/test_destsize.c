#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lz4.h"
int main(void) {
    char plain[8192], comp[8192], out[8192], wrk[1<<16];
    for (int i = 0; i < 8192; i++) plain[i] = (char)(i % 13);
    int src = 8192;
    int cl = LZ4_compress_destSize(plain, comp, &src, 200, wrk);
    int r = LZ4_decompress_safe(comp, out, cl, 8192);
    printf("LZ4_compress_destSize clen=%d consumed=%d decomp=%d match=%d\n",
           cl, src, r, (cl > 0 && src <= 8192 && r == src && !memcmp(out, plain, src)));
    return (cl <= 0 || r != src || memcmp(out, plain, src)) ? 1 : 0;
}
