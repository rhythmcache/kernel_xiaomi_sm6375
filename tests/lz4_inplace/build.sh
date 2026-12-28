#!/bin/bash
set -e
cd "$(dirname "$0")"
ROOT="$(cd ../../ && pwd)"
# Same flags as kernel lib/lz4/Makefile, plus arch/NEON config defines
FLAGS="-O3 -DLZ4_FREESTANDING=1 -DLZ4_FAST_DEC_LOOP=1 -DCONFIG_ARM64 -DCONFIG_KERNEL_MODE_NEON"
INC="-I$ROOT/lib/lz4 -Ishim"
clang $FLAGS $INC -c "$ROOT/lib/lz4/lz4.c" -o lz4.o
clang $FLAGS $INC -c "$ROOT/lib/lz4/lz4armv8/lz4armv8.S" -o lz4armv8.o
clang $FLAGS $INC -c "$ROOT/lib/lz4/lz4armv8/lz4accel.c" -o lz4accel.o
# Pure-C copy of the same lz4.c for reference / C-fallback bridge
clang -O3 -DLZ4_FREESTANDING=1 -DLZ4_FAST_DEC_LOOP=1 $INC -c lz4_cbridge.c -o lz4_cbridge_raw.o
llvm-objcopy --prefix-symbols=c_ lz4_cbridge_raw.o lz4_cbridge.o
echo "built lz4.o lz4armv8.o lz4accel.o lz4_cbridge.o"
