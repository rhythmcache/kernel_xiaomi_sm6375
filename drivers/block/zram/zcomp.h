/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Copyright (C) 2014 Sergey Senozhatsky.
 */

#ifndef _ZCOMP_H_
#define _ZCOMP_H_

#include <linux/mutex.h>
#include <linux/rwsem.h>

struct zcomp_cstrm {
	struct mutex lock;
	/* compression buffer */
	void *buffer;
	struct crypto_comp *tfm;
};

struct zcomp_dstrm {
	struct rw_semaphore lock;
	/* decompression buffer */
	void *local_copy;
	struct crypto_comp *tfm;
};

/* dynamic per-device compression frontend */
struct zcomp {
	struct zcomp_cstrm __percpu *cstream;
	struct zcomp_cstrm *recomp_cstream;
	struct zcomp_dstrm __percpu *dstream;
	struct crypto_comp *shared_dtfm;
	const char *name;
	bool stateless_decomp;
	struct hlist_node node;
};

int zcomp_cpu_up_prepare(unsigned int cpu, struct hlist_node *node);
int zcomp_cpu_dead(unsigned int cpu, struct hlist_node *node);
ssize_t zcomp_available_show(const char *comp, char *buf);
bool zcomp_available_algorithm(const char *comp);

struct zcomp *zcomp_create(const char *comp, bool is_primary);
void zcomp_destroy(struct zcomp *comp);

struct zcomp_cstrm *zcomp_cstrm_get(struct zcomp *comp);
void zcomp_cstrm_put(struct zcomp_cstrm *zstrm);

struct zcomp_dstrm *zcomp_dstrm_get(struct zcomp *comp, bool exclusive);
void zcomp_dstrm_put(struct zcomp *comp, struct zcomp_dstrm *zstrm,
		     bool exclusive);

int zcomp_compress(struct zcomp_cstrm *zstrm,
		const void *src, unsigned int *dst_len);

int zcomp_decompress(struct zcomp_dstrm *zstrm,
		const void *src, unsigned int src_len, void *dst);

int zcomp_decompress_atomic(struct zcomp_dstrm *zstrm,
		const void *src, unsigned int src_len, void *dst);
#endif /* _ZCOMP_H_ */
