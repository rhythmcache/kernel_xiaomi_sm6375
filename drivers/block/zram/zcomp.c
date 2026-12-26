// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2014 Sergey Senozhatsky.
 */

#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/err.h>
#include <linux/slab.h>
#include <linux/wait.h>
#include <linux/sched.h>
#include <linux/cpuhotplug.h>
#include <linux/crypto.h>
#include <linux/vmalloc.h>

#include "zcomp.h"

static const char * const backends[] = {
#if IS_ENABLED(CONFIG_CRYPTO_LZO)
	"lzo",
	"lzo-rle",
#endif
#if IS_ENABLED(CONFIG_CRYPTO_LZ4)
	"lz4",
#endif
#if IS_ENABLED(CONFIG_CRYPTO_LZ4HC)
	"lz4hc",
#endif
#if IS_ENABLED(CONFIG_CRYPTO_842)
	"842",
#endif
#if IS_ENABLED(CONFIG_CRYPTO_ZSTD)
	"zstd",
#endif
	NULL
};

static bool zcomp_stateless_decomp(const char *comp)
{
	return !strcmp(comp, "lz4") || !strcmp(comp, "lz4hc") ||
	       !strcmp(comp, "lzo") || !strcmp(comp, "lzo-rle");
}

static void zcomp_cstrm_ctx_free(struct zcomp_cstrm *zstrm)
{
	if (!IS_ERR_OR_NULL(zstrm->tfm))
		crypto_free_comp(zstrm->tfm);
	zstrm->tfm = NULL;
}

static void zcomp_cstrm_free(struct zcomp_cstrm *zstrm)
{
	zcomp_cstrm_ctx_free(zstrm);
	vfree(zstrm->buffer);
	zstrm->buffer = NULL;
}

static int zcomp_cstrm_ctx_init(struct zcomp *comp, struct zcomp_cstrm *zstrm)
{
	zstrm->tfm = crypto_alloc_comp(comp->name, 0, 0);
	if (IS_ERR_OR_NULL(zstrm->tfm)) {
		zstrm->tfm = NULL;
		return -ENOMEM;
	}
	return 0;
}

static void zcomp_dstrm_ctx_free(struct zcomp *comp, struct zcomp_dstrm *zstrm)
{
	if (comp->shared_dtfm) {
		zstrm->tfm = NULL;
		return;
	}
	if (!IS_ERR_OR_NULL(zstrm->tfm))
		crypto_free_comp(zstrm->tfm);
	zstrm->tfm = NULL;
}

static void zcomp_dstrm_free(struct zcomp *comp, struct zcomp_dstrm *zstrm)
{
	zcomp_dstrm_ctx_free(comp, zstrm);
	vfree(zstrm->local_copy);
	zstrm->local_copy = NULL;
}

static int zcomp_dstrm_ctx_init(struct zcomp *comp, struct zcomp_dstrm *zstrm)
{
	if (comp->shared_dtfm)
		return 0;
	zstrm->tfm = crypto_alloc_comp(comp->name, 0, 0);
	if (IS_ERR_OR_NULL(zstrm->tfm)) {
		zstrm->tfm = NULL;
		return -ENOMEM;
	}
	return 0;
}

bool zcomp_available_algorithm(const char *comp)
{
	int i;

	i = __sysfs_match_string(backends, -1, comp);
	if (i >= 0)
		return true;

	/*
	 * Crypto does not ignore a trailing new line symbol,
	 * so make sure you don't supply a string containing
	 * one.
	 * This also means that we permit zcomp initialisation
	 * with any compressing algorithm known to crypto api.
	 */
	return crypto_has_comp(comp, 0, 0) == 1;
}

/* show available compressors */
ssize_t zcomp_available_show(const char *comp, char *buf)
{
	bool known_algorithm = false;
	ssize_t sz = 0;
	int i = 0;

	for (; backends[i]; i++) {
		if (!strcmp(comp, backends[i])) {
			known_algorithm = true;
			sz += scnprintf(buf + sz, PAGE_SIZE - sz - 2,
					"[%s] ", backends[i]);
		} else {
			sz += scnprintf(buf + sz, PAGE_SIZE - sz - 2,
					"%s ", backends[i]);
		}
	}

	/*
	 * Out-of-tree module known to crypto api or a missing
	 * entry in `backends'.
	 */
	if (!known_algorithm && crypto_has_comp(comp, 0, 0) == 1)
		sz += scnprintf(buf + sz, PAGE_SIZE - sz - 2,
				"[%s] ", comp);

	sz += scnprintf(buf + sz, PAGE_SIZE - sz, "\n");
	return sz;
}

struct zcomp_cstrm *zcomp_cstrm_get(struct zcomp *comp)
{
	if (comp->recomp_cstream) {
		mutex_lock(&comp->recomp_cstream->lock);
		return comp->recomp_cstream;
	}

	for (;;) {
		struct zcomp_cstrm *zstrm = raw_cpu_ptr(comp->cstream);

		/*
		 * Inspired by zswap
		 *
		 * stream is returned with ->lock locked which prevents
		 * cpu_dead() from releasing this stream under us, however
		 * there is still a race window between raw_cpu_ptr() and
		 * mutex_lock(), during which we could have been migrated
		 * from a CPU that has already destroyed its stream.  If
		 * so then unlock and re-try on the current CPU.
		 */
		mutex_lock(&zstrm->lock);
		if (likely(zstrm->buffer))
			return zstrm;
		mutex_unlock(&zstrm->lock);
	}
}

void zcomp_cstrm_put(struct zcomp_cstrm *zstrm)
{
	mutex_unlock(&zstrm->lock);
}

static bool zcomp_dstrm_trylock_excl(struct zcomp_dstrm *zstrm)
{
	if (!down_write_trylock(&zstrm->lock))
		return false;
	if (likely(zstrm->local_copy))
		return true;
	up_write(&zstrm->lock);
	return false;
}

struct zcomp_dstrm *zcomp_dstrm_get(struct zcomp *comp, bool exclusive)
{
	bool excl = exclusive || !comp->stateless_decomp;
	int cpu, start_cpu;

	for (;;) {
		struct zcomp_dstrm *zstrm;

		if (excl) {
			/*
			 * Borrow an idle decompression stream from another CPU
			 * before blocking on the local CPU's exclusive lock.
			 */
			start_cpu = raw_smp_processor_id();
			for_each_online_cpu(cpu) {
				int target = (start_cpu + cpu) % nr_cpu_ids;

				if (!cpu_online(target))
					continue;
				zstrm = per_cpu_ptr(comp->dstream, target);
				if (zcomp_dstrm_trylock_excl(zstrm))
					return zstrm;
			}
		}

		zstrm = raw_cpu_ptr(comp->dstream);
		if (excl)
			down_write(&zstrm->lock);
		else
			down_read(&zstrm->lock);

		if (likely(zstrm->local_copy))
			return zstrm;

		if (excl)
			up_write(&zstrm->lock);
		else
			up_read(&zstrm->lock);
	}
}

void zcomp_dstrm_put(struct zcomp *comp, struct zcomp_dstrm *zstrm,
		     bool exclusive)
{
	if (exclusive || !comp->stateless_decomp)
		up_write(&zstrm->lock);
	else
		up_read(&zstrm->lock);
}

int zcomp_compress(struct zcomp_cstrm *zstrm,
		const void *src, unsigned int *dst_len)
{
	/*
	 * Our dst memory (zstrm->buffer) is always `2 * PAGE_SIZE' sized
	 * because sometimes we can endup having a bigger compressed data
	 * due to various reasons: for example compression algorithms tend
	 * to add some padding to the compressed buffer. Speaking of padding,
	 * comp algorithm `842' pads the compressed length to multiple of 8
	 * and returns -ENOSP when the dst memory is not big enough, which
	 * is not something that ZRAM wants to see. We can handle the
	 * `compressed_size > PAGE_SIZE' case easily in ZRAM, but when we
	 * receive -ERRNO from the compressing backend we can't help it
	 * anymore. To make `842' happy we need to tell the exact size of
	 * the dst buffer, zram_drv will take care of the fact that
	 * compressed buffer is too big.
	 */
	*dst_len = PAGE_SIZE * 2;

	might_sleep();
	return crypto_comp_compress(zstrm->tfm,
			src, PAGE_SIZE,
			zstrm->buffer, dst_len);
}

int zcomp_decompress(struct zcomp_dstrm *zstrm,
		const void *src, unsigned int src_len, void *dst)
{
	unsigned int dst_len = PAGE_SIZE;

	might_sleep();
	return crypto_comp_decompress(zstrm->tfm,
			src, src_len,
			dst, &dst_len);
}

int zcomp_decompress_atomic(struct zcomp_dstrm *zstrm,
		const void *src, unsigned int src_len, void *dst)
{
	unsigned int dst_len = PAGE_SIZE;

	return crypto_comp_decompress(zstrm->tfm,
			src, src_len,
			dst, &dst_len);
}

int zcomp_cpu_up_prepare(unsigned int cpu, struct hlist_node *node)
{
	struct zcomp *comp = hlist_entry(node, struct zcomp, node);
	struct zcomp_cstrm *cstrm = NULL;
	struct zcomp_dstrm *dstrm = per_cpu_ptr(comp->dstream, cpu);
	void *buffer = NULL, *local_copy;
	int ret;

	/*
	 * Allocate outside stream locks: allocations use GFP_KERNEL and
	 * may recurse into direct reclaim (zram swap), which acquires
	 * cstrm->lock.  Initializing ->tfm in place is safe while
	 * ->buffer / ->local_copy remain NULL.
	 */
	if (comp->cstream) {
		cstrm = per_cpu_ptr(comp->cstream, cpu);
		if (WARN_ON(cstrm->buffer))
			cstrm = NULL;
		else {
			ret = zcomp_cstrm_ctx_init(comp, cstrm);
			if (ret)
				goto err;
			buffer = vzalloc(2 * PAGE_SIZE);
			if (!buffer) {
				ret = -ENOMEM;
				goto err_cctx;
			}
		}
	}

	if (WARN_ON(dstrm->local_copy))
		goto publish_cstrm;

	ret = zcomp_dstrm_ctx_init(comp, dstrm);
	if (ret)
		goto err_cbuf;

	local_copy = vzalloc(PAGE_SIZE);
	if (!local_copy) {
		ret = -ENOMEM;
		goto err_dctx;
	}

	/*
	 * Publish under the stream locks to serialize with tasks that may
	 * hold a stale pointer to this CPU's stream across an offline/online
	 * cycle and to order ->tfm initialization before buffer visibility.
	 */
	down_write(&dstrm->lock);
	if (comp->shared_dtfm)
		dstrm->tfm = comp->shared_dtfm;
	dstrm->local_copy = local_copy;
	up_write(&dstrm->lock);

publish_cstrm:
	if (cstrm) {
		mutex_lock(&cstrm->lock);
		cstrm->buffer = buffer;
		mutex_unlock(&cstrm->lock);
	}
	return 0;

err_dctx:
	zcomp_dstrm_ctx_free(comp, dstrm);
err_cbuf:
	vfree(buffer);
err_cctx:
	if (cstrm)
		zcomp_cstrm_ctx_free(cstrm);
err:
	pr_err("Can't allocate a compression stream\n");
	return ret;
}

int zcomp_cpu_dead(unsigned int cpu, struct hlist_node *node)
{
	struct zcomp *comp = hlist_entry(node, struct zcomp, node);
	struct zcomp_dstrm *dstrm = per_cpu_ptr(comp->dstream, cpu);

	if (comp->cstream) {
		struct zcomp_cstrm *cstrm = per_cpu_ptr(comp->cstream, cpu);

		mutex_lock(&cstrm->lock);
		zcomp_cstrm_free(cstrm);
		mutex_unlock(&cstrm->lock);
	}

	down_write(&dstrm->lock);
	zcomp_dstrm_free(comp, dstrm);
	up_write(&dstrm->lock);
	return 0;
}

static int zcomp_init(struct zcomp *comp, bool is_primary)
{
	int ret, cpu;

	if (is_primary) {
		comp->cstream = alloc_percpu(struct zcomp_cstrm);
		if (!comp->cstream)
			return -ENOMEM;

		for_each_possible_cpu(cpu)
			mutex_init(&per_cpu_ptr(comp->cstream, cpu)->lock);
	} else {
		comp->recomp_cstream = kzalloc(sizeof(*comp->recomp_cstream),
					       GFP_KERNEL);
		if (!comp->recomp_cstream)
			return -ENOMEM;

		mutex_init(&comp->recomp_cstream->lock);
		ret = zcomp_cstrm_ctx_init(comp, comp->recomp_cstream);
		if (ret)
			goto free_recomp;

		comp->recomp_cstream->buffer = vzalloc(2 * PAGE_SIZE);
		if (!comp->recomp_cstream->buffer) {
			ret = -ENOMEM;
			goto free_recomp;
		}
	}

	if (comp->stateless_decomp) {
		comp->shared_dtfm = crypto_alloc_comp(comp->name, 0, 0);
		if (IS_ERR_OR_NULL(comp->shared_dtfm)) {
			comp->shared_dtfm = NULL;
			ret = -ENOMEM;
			goto free_cstream;
		}
	}

	comp->dstream = alloc_percpu(struct zcomp_dstrm);
	if (!comp->dstream) {
		ret = -ENOMEM;
		goto free_shared_dtfm;
	}

	for_each_possible_cpu(cpu)
		init_rwsem(&per_cpu_ptr(comp->dstream, cpu)->lock);

	ret = cpuhp_state_add_instance(CPUHP_ZCOMP_PREPARE, &comp->node);
	if (ret < 0)
		goto free_dstream;
	return 0;

free_dstream:
	free_percpu(comp->dstream);
free_shared_dtfm:
	if (comp->shared_dtfm) {
		crypto_free_comp(comp->shared_dtfm);
		comp->shared_dtfm = NULL;
	}
free_cstream:
	if (comp->cstream)
		free_percpu(comp->cstream);
free_recomp:
	if (comp->recomp_cstream) {
		zcomp_cstrm_free(comp->recomp_cstream);
		kfree(comp->recomp_cstream);
	}
	return ret;
}

void zcomp_destroy(struct zcomp *comp)
{
	cpuhp_state_remove_instance(CPUHP_ZCOMP_PREPARE, &comp->node);
	free_percpu(comp->dstream);
	if (comp->shared_dtfm) {
		crypto_free_comp(comp->shared_dtfm);
		comp->shared_dtfm = NULL;
	}
	if (comp->cstream)
		free_percpu(comp->cstream);
	if (comp->recomp_cstream) {
		zcomp_cstrm_free(comp->recomp_cstream);
		kfree(comp->recomp_cstream);
	}
	kfree(comp);
}

/*
 * search available compressors for requested algorithm.
 * allocate new zcomp and initialize it. return compressing
 * backend pointer or ERR_PTR if things went bad. ERR_PTR(-EINVAL)
 * if requested algorithm is not supported, ERR_PTR(-ENOMEM) in
 * case of allocation error, or any other error potentially
 * returned by zcomp_init().
 */
struct zcomp *zcomp_create(const char *compress, bool is_primary)
{
	struct zcomp *comp;
	int error;

	if (!zcomp_available_algorithm(compress))
		return ERR_PTR(-EINVAL);

	comp = kzalloc(sizeof(struct zcomp), GFP_KERNEL);
	if (!comp)
		return ERR_PTR(-ENOMEM);

	comp->name = compress;
	comp->stateless_decomp = zcomp_stateless_decomp(compress);
	error = zcomp_init(comp, is_primary);
	if (error) {
		kfree(comp);
		return ERR_PTR(error);
	}
	return comp;
}
