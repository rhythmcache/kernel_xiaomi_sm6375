/* SPDX-License-Identifier: BSD-2-Clause */
// LZ4 compatibility wrapper for Linux kernel

#ifndef __LINUX_LZ4_H__
#define __LINUX_LZ4_H__

#include <linux/build_bug.h>
#include "../../lib/lz4/lz4.h"
#include "../../lib/lz4/lz4hc.h"

#define LZ4_MEM_COMPRESS	LZ4_STREAM_MINSIZE
#define LZ4HC_MEM_COMPRESS	LZ4_STREAMHC_MINSIZE

#define LZ4HC_MIN_CLEVEL	LZ4HC_CLEVEL_MIN
#define LZ4HC_DEFAULT_CLEVEL	LZ4HC_CLEVEL_DEFAULT
#define LZ4HC_MAX_CLEVEL	LZ4HC_CLEVEL_MAX

/* Caller-provided workspaces (LZ4_MEM_COMPRESS / LZ4HC_MEM_COMPRESS) must
 * cover the v1.12.0 state structs used by LZ4_compress_default/fast/HC and
 * LZ4_compress_destSize_extState. */
static_assert(LZ4_MEM_COMPRESS >= sizeof(LZ4_stream_t),
	      "LZ4_MEM_COMPRESS too small for LZ4_stream_t");
static_assert(LZ4HC_MEM_COMPRESS >= sizeof(LZ4_streamHC_t),
	      "LZ4HC_MEM_COMPRESS too small for LZ4_streamHC_t");

#endif
