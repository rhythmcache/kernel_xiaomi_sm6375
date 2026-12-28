// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2019 HUAWEI, Inc.
 *             https://www.huawei.com/
 */
#include "compress.h"
#include <linux/module.h>
#include <linux/lz4.h>
#include <linux/crc32.h>

#ifndef LZ4_DISTANCE_MAX	/* history window size */
#define LZ4_DISTANCE_MAX 65535	/* set to maximum value by default */
#endif

#define LZ4_MAX_DISTANCE_PAGES	(DIV_ROUND_UP(LZ4_DISTANCE_MAX, PAGE_SIZE) + 1)
#ifndef LZ4_DECOMPRESS_INPLACE_MARGIN
#define LZ4_DECOMPRESS_INPLACE_MARGIN(srcsize)  (((srcsize) >> 8) + 32)
#endif

struct z_erofs_decompressor {
	/*
	 * if destpages have sparsed pages, fill them with bounce pages.
	 * it also check whether destpages indicate continuous physical memory.
	 */
	int (*prepare_destpages)(struct z_erofs_decompress_req *rq,
				 struct list_head *pagepool);
	int (*decompress)(struct z_erofs_decompress_req *rq, u8 *dst);
	char *name;
};

int z_erofs_load_lz4_config(struct super_block *sb,
			    struct erofs_super_block *dsb,
			    struct z_erofs_lz4_cfgs *lz4, int size)
{
	struct erofs_sb_info *sbi = EROFS_SB(sb);
	u16 distance;

	if (lz4) {
		if (size < sizeof(struct z_erofs_lz4_cfgs)) {
			erofs_err(sb, "invalid lz4 cfgs, size=%u", size);
			return -EINVAL;
		}
		distance = le16_to_cpu(lz4->max_distance);

		sbi->lz4.max_pclusterblks = le16_to_cpu(lz4->max_pclusterblks);
		if (!sbi->lz4.max_pclusterblks) {
			sbi->lz4.max_pclusterblks = 1;	/* reserved case */
		} else if (sbi->lz4.max_pclusterblks >
			   Z_EROFS_PCLUSTER_MAX_SIZE / EROFS_BLKSIZ) {
			erofs_err(sb, "too large lz4 pclusterblks %u",
				  sbi->lz4.max_pclusterblks);
			return -EINVAL;
		} else if (sbi->lz4.max_pclusterblks >= 2) {
			erofs_info(sb, "EXPERIMENTAL big pcluster feature in use. Use at your own risk!");
		}
	} else {
		distance = le16_to_cpu(dsb->u1.lz4_max_distance);
		sbi->lz4.max_pclusterblks = 1;
	}

	sbi->lz4.max_distance_pages = distance ?
					DIV_ROUND_UP(distance, PAGE_SIZE) + 1 :
					LZ4_MAX_DISTANCE_PAGES;
	return z_erofs_gbuf_growsize(sbi->lz4.max_pclusterblks);
}

static int z_erofs_oneshot_prepare_dstpages(struct z_erofs_decompress_req *rq,
					    struct list_head *pagepool)
{
	const unsigned int nr =
		PAGE_ALIGN(rq->pageofs_out + rq->outputsize) >> PAGE_SHIFT;
	void *kaddr = NULL;
	unsigned int i;

	for (i = 0; i < nr; ++i) {
		struct page *const page = rq->out[i];
		struct page *victim;

		if (page) {
			if (!PageHighMem(page)) {
				if (!i) {
					kaddr = page_address(page);
					continue;
				}
				if (kaddr &&
				    kaddr + PAGE_SIZE == page_address(page)) {
					kaddr += PAGE_SIZE;
					continue;
				}
			}
		} else {
			victim = __erofs_allocpage(pagepool, rq->gfp, true);
			if (!victim)
				return -ENOMEM;
			set_page_private(victim, Z_EROFS_SHORTLIVED_PAGE);
			rq->out[i] = victim;
		}
		kaddr = NULL;
	}
	return kaddr ? 1 : 0;
}

static void *z_erofs_handle_inplace_io(struct z_erofs_decompress_req *rq,
			void *inpage, void *out, unsigned int *inputmargin,
			int *maptype, bool support_0padding)
{
	unsigned int nrpages_in, nrpages_out;
	unsigned int ofull, oend, inputsize, total, i;
	struct page **in;
	void *src, *tmp;

	inputsize = rq->inputsize;
	nrpages_in = PAGE_ALIGN(rq->pageofs_in + inputsize) >> PAGE_SHIFT;
	oend = rq->pageofs_out + rq->outputsize;
	ofull = PAGE_ALIGN(oend);
	nrpages_out = ofull >> PAGE_SHIFT;

	if (rq->inplace_io) {
		if (rq->partial_decoding || !support_0padding ||
		    nrpages_out < nrpages_in ||
		    ofull - oend < LZ4_DECOMPRESS_INPLACE_MARGIN(inputsize))
			goto docopy;

		for (i = 0; i < nrpages_in; ++i)
			if (rq->out[nrpages_out - nrpages_in + i] !=
			    rq->in[i])
				goto docopy;
		kunmap_atomic(inpage);
		*maptype = 3;
		return out + ((nrpages_out - nrpages_in) << PAGE_SHIFT);
	}

	if (nrpages_in <= 1) {
		*maptype = 0;
		return inpage;
	}
	kunmap_atomic(inpage);
	src = erofs_vm_map_ram(rq->in, nrpages_in);
	if (!src)
		return ERR_PTR(-ENOMEM);
	*maptype = 1;
	return src;

docopy:
	/* Or copy compressed data which can be overlapped to global buffer */
	in = rq->in;
	src = z_erofs_get_gbuf(nrpages_in);
	if (!src) {
		DBG_BUGON(1);
		kunmap_atomic(inpage);
		return ERR_PTR(-EFAULT);
	}

	tmp = src;
	total = rq->inputsize;
	while (total) {
		unsigned int page_copycnt =
			min_t(unsigned int, total, PAGE_SIZE - *inputmargin);

		if (!inpage)
			inpage = kmap_atomic(*in);
		memcpy(tmp, inpage + *inputmargin, page_copycnt);
		kunmap_atomic(inpage);
		inpage = NULL;
		tmp += page_copycnt;
		total -= page_copycnt;
		++in;
		*inputmargin = 0;
	}
	*maptype = 2;
	return src;
}

static int z_erofs_lz4_decompress(struct z_erofs_decompress_req *rq, u8 *dst)
{
	unsigned int inputmargin;
	u8 *out, *headpage, *src;
	bool support_0padding, has_diag;
	u32 crc_before = 0, crc_after = 0;
	int ret, maptype, ret_asm = 0, ret_c = 0;

	DBG_BUGON(*rq->in == NULL);
	headpage = kmap_atomic(*rq->in);
	inputmargin = rq->pageofs_in;
	support_0padding = false;

	/* decompression inplace is only safe when 0padding is enabled */
	if (erofs_sb_has_lz4_0padding(EROFS_SB(rq->sb))) {
		support_0padding = true;

		while (!headpage[inputmargin & ~PAGE_MASK]) {
			if (!(++inputmargin & ~PAGE_MASK))
				break;
		}

		if (inputmargin - rq->pageofs_in >= rq->inputsize) {
			kunmap_atomic(headpage);
			return -EIO;
		}
	}

	rq->inputsize -= inputmargin - rq->pageofs_in;
	src = z_erofs_handle_inplace_io(rq, headpage, dst, &inputmargin,
					&maptype, support_0padding);
	if (IS_ERR(src))
		return PTR_ERR(src);

	out = dst + rq->pageofs_out;
	has_diag = rq->diag_in && rq->diag_out;
	if (rq->diag_in) {
		memcpy(rq->diag_in, src + inputmargin, rq->inputsize);
		crc_before = crc32_le(0, rq->diag_in, rq->inputsize);
	}

	/* legacy format could compress extra data in a pcluster. */
	if (rq->partial_decoding || !support_0padding)
		ret = LZ4_decompress_safe_partial(src + inputmargin, out,
				rq->inputsize, rq->outputsize, rq->outputsize);
	else
		ret = LZ4_decompress_safe(src + inputmargin, out,
					  rq->inputsize, rq->outputsize);

	if (ret != rq->outputsize) {
		crc_after = crc32_le(0, src + inputmargin, rq->inputsize);
		if (has_diag) {
			if (rq->partial_decoding || !support_0padding) {
				ret_asm = LZ4_decompress_safe_partial(
					rq->diag_in, rq->diag_out,
					rq->inputsize, rq->outputsize,
					rq->outputsize);
				ret_c = LZ4_decompress_safe_partial_generic(
					rq->diag_in, rq->diag_out,
					rq->inputsize, rq->outputsize,
					rq->outputsize);
			} else {
				ret_asm = LZ4_decompress_safe(
					rq->diag_in, rq->diag_out,
					rq->inputsize, rq->outputsize);
				ret_c = LZ4_decompress_safe_generic(
					rq->diag_in, rq->diag_out,
					rq->inputsize, rq->outputsize);
			}
		}

		erofs_err(rq->sb,
			  "failed to decompress %d in[%u, %u] out[%u] partial=%d inplace=%d pofs_in=%u pofs_out=%u in_buf=%d out_buf=%u crc_pre=0x%08x crc_post=0x%08x in=%px out=%px diag_in=%px diag_out=%px retry_skipped=%d retry_asm=%d retry_c=%d",
			  ret, rq->inputsize, inputmargin, rq->outputsize,
			  rq->partial_decoding, rq->inplace_io,
			  rq->pageofs_in, rq->pageofs_out,
			  maptype, rq->dst_maptype,
			  crc_before, crc_after,
			  src + inputmargin, out,
			  rq->diag_in, rq->diag_out,
			  !has_diag, ret_asm, ret_c);

		print_hex_dump(KERN_DEBUG, "[ in]: ", DUMP_PREFIX_OFFSET,
			       16, 1, src + inputmargin, rq->inputsize, true);
		print_hex_dump(KERN_DEBUG, "[out]: ", DUMP_PREFIX_OFFSET,
			       16, 1, out, rq->outputsize, true);

		if (ret >= 0)
			memset(out + ret, 0, rq->outputsize - ret);
		ret = -EIO;
	} else {
		ret = 0;
	}

	if (maptype == 0) {
		kunmap_atomic(src);
	} else if (maptype == 1) {
		vm_unmap_ram(src, PAGE_ALIGN(rq->inputsize) >> PAGE_SHIFT);
	} else if (maptype == 2) {
		z_erofs_put_gbuf(src);
	} else if (maptype != 3) {
		DBG_BUGON(1);
		return -EFAULT;
	}
	return ret;
}

static struct z_erofs_decompressor decompressors[] = {
	[Z_EROFS_COMPRESSION_SHIFTED] = {
		.name = "shifted"
	},
	[Z_EROFS_COMPRESSION_INTERLACED] = {
		.name = "interlaced"
	},
	[Z_EROFS_COMPRESSION_LZ4] = {
		.prepare_destpages = z_erofs_oneshot_prepare_dstpages,
		.decompress = z_erofs_lz4_decompress,
		.name = "lz4"
	},
};

static void copy_from_pcpubuf(struct page **out, const char *dst,
			      unsigned short pageofs_out,
			      unsigned int outputsize)
{
	const char *end = dst + outputsize;
	const unsigned int righthalf = PAGE_SIZE - pageofs_out;
	const char *cur = dst - pageofs_out;

	while (cur < end) {
		struct page *const page = *out++;

		if (page) {
			char *buf = kmap_atomic(page);

			if (cur >= dst) {
				memcpy(buf, cur, min_t(uint, PAGE_SIZE,
						       end - cur));
			} else {
				memcpy(buf + pageofs_out, cur + pageofs_out,
				       min_t(uint, righthalf, end - cur));
			}
			kunmap_atomic(buf);
		}
		cur += PAGE_SIZE;
	}
}

static int z_erofs_decompress_generic(struct z_erofs_decompress_req *rq,
				      struct list_head *pagepool)
{
	const unsigned int nrpages_out =
		PAGE_ALIGN(rq->pageofs_out + rq->outputsize) >> PAGE_SHIFT;
	const struct z_erofs_decompressor *alg = decompressors + rq->alg;
	unsigned int dst_maptype;
	void *dst;
	int ret;

	if (rq->alg == Z_EROFS_COMPRESSION_LZ4) {
		rq->diag_in = kvmalloc(rq->inputsize, rq->gfp | __GFP_NOWARN);
		rq->diag_out = kvmalloc(rq->outputsize, rq->gfp | __GFP_NOWARN);
	}

	/* two optimized fast paths only for non bigpcluster cases yet */
	if (rq->inputsize <= PAGE_SIZE) {
		if (nrpages_out == 1 && !rq->inplace_io) {
			DBG_BUGON(!*rq->out);
			dst = kmap_atomic(*rq->out);
			dst_maptype = 0;
			goto dstmap_out;
		}

		/*
		 * For the case of small output size (especially much less
		 * than PAGE_SIZE), memcpy the decompressed data rather than
		 * compressed data is preferred.
		 */
		if (rq->outputsize <= PAGE_SIZE * 7 / 8) {
			dst = z_erofs_get_gbuf(1);
			if (!dst) {
				/* should not happen unless gbuf is disabled */
				ret = -EFAULT;
				goto out_free_diag;
			}

			rq->inplace_io = false;
			rq->dst_maptype = 3;
			ret = alg->decompress(rq, dst);
			if (!ret)
				copy_from_pcpubuf(rq->out, dst, rq->pageofs_out,
						  rq->outputsize);

			z_erofs_put_gbuf(dst);
			goto out_free_diag;
		}
	}

	/* general decoding path which can be used for all cases */
	ret = alg->prepare_destpages(rq, pagepool);
	if (ret < 0)
		goto out_free_diag;
	if (ret) {
		dst = page_address(*rq->out);
		dst_maptype = 1;
		goto dstmap_out;
	}

	dst = erofs_vm_map_ram(rq->out, nrpages_out);
	if (!dst) {
		ret = -ENOMEM;
		goto out_free_diag;
	}
	dst_maptype = 2;

dstmap_out:
	rq->dst_maptype = dst_maptype;
	ret = alg->decompress(rq, dst);

	if (!dst_maptype)
		kunmap_atomic(dst);
	else if (dst_maptype == 2)
		vm_unmap_ram(dst, nrpages_out);
out_free_diag:
	kvfree(rq->diag_in);
	kvfree(rq->diag_out);
	rq->diag_in = NULL;
	rq->diag_out = NULL;
	return ret;
}

static int z_erofs_shifted_transform(const struct z_erofs_decompress_req *rq,
				     struct list_head *pagepool)
{
	const unsigned int nrpages_out =
		PAGE_ALIGN(rq->pageofs_out + rq->outputsize) >> PAGE_SHIFT;
	const unsigned int righthalf = min_t(unsigned int,
					     PAGE_SIZE - rq->pageofs_out,
					     rq->outputsize);
	const unsigned int lefthalf = rq->outputsize - righthalf;
	unsigned int pi;
	unsigned char *src, *dst;

	if (nrpages_out > 2) {
		DBG_BUGON(1);
		return -EIO;
	}

	if (rq->out[0] == *rq->in) {
		DBG_BUGON(nrpages_out != 1);
		return 0;
	}

	src = kmap_atomic(*rq->in);
	if (rq->alg == Z_EROFS_COMPRESSION_INTERLACED) {
		unsigned int bs = rq->sb->s_blocksize;
		unsigned int cur = bs - (rq->pageofs_out & (bs - 1));

		pi = (rq->pageofs_in + rq->inputsize - cur) & ~PAGE_MASK;
	} else {
		pi = rq->pageofs_in;
	}

	if (rq->out[0]) {
		dst = kmap_atomic(rq->out[0]);
		memcpy(dst + rq->pageofs_out, src + pi, righthalf);
		kunmap_atomic(dst);
	}

	if (nrpages_out == 2 && lefthalf) {
		unsigned int lpi = (rq->alg == Z_EROFS_COMPRESSION_INTERLACED) ?
				   0 : rq->pageofs_in + righthalf;

		DBG_BUGON(!rq->out[1]);
		if (rq->out[1] == *rq->in) {
			if (lpi)
				memmove(src, src + lpi, lefthalf);
		} else {
			dst = kmap_atomic(rq->out[1]);
			memcpy(dst, src + lpi, lefthalf);
			kunmap_atomic(dst);
		}
	}
	kunmap_atomic(src);
	return 0;
}

int z_erofs_decompress(struct z_erofs_decompress_req *rq,
		       struct list_head *pagepool)
{
	if (rq->alg == Z_EROFS_COMPRESSION_SHIFTED ||
	    rq->alg == Z_EROFS_COMPRESSION_INTERLACED)
		return z_erofs_shifted_transform(rq, pagepool);
	return z_erofs_decompress_generic(rq, pagepool);
}
