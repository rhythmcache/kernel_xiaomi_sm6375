/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_PAGE_COUNTER_H
#define _LINUX_PAGE_COUNTER_H

#include <linux/atomic.h>
#include <linux/cache.h>
#include <linux/kernel.h>
#include <asm/page.h>

struct page_counter {
	/*
	 * Make sure 'usage' does not share a cacheline with any other field.
	 * The memcg->memory.usage is a hot member of struct mem_cgroup.
	 */
	atomic_long_t usage;
	unsigned long failcnt; /* v1-only field */

	/* effective memory.min and memory.min usage tracking */
	unsigned long emin ____cacheline_aligned_in_smp;
	atomic_long_t min_usage;
	atomic_long_t children_min_usage;

	/* effective memory.low and memory.low usage tracking */
	unsigned long elow;
	atomic_long_t low_usage;
	atomic_long_t children_low_usage;

	/* legacy */
	unsigned long watermark;

	/* Keep all the read-mostly fields in a separate cacheline. */
	unsigned long min ____cacheline_aligned_in_smp;
	unsigned long low;
	unsigned long max;
	struct page_counter *parent;

	/* Only the first counter (memory) supports min/low protection. */
	bool protection_support;
} ____cacheline_internodealigned_in_smp;

#if BITS_PER_LONG == 32
#define PAGE_COUNTER_MAX LONG_MAX
#else
#define PAGE_COUNTER_MAX (LONG_MAX / PAGE_SIZE)
#endif

static inline void page_counter_init(struct page_counter *counter,
				     struct page_counter *parent,
				     bool protection_support)
{
	atomic_long_set(&counter->usage, 0);
	WRITE_ONCE(counter->max, PAGE_COUNTER_MAX);
	counter->parent = parent;
	counter->protection_support = protection_support;
}

static inline unsigned long page_counter_read(const struct page_counter *counter)
{
	return atomic_long_read(&counter->usage);
}

long page_counter_margin(const struct page_counter *counter);
void page_counter_cancel(struct page_counter *counter, unsigned long nr_pages);
void page_counter_charge(struct page_counter *counter, unsigned long nr_pages);
bool page_counter_try_charge(struct page_counter *counter,
			     unsigned long nr_pages,
			     struct page_counter **fail);
void page_counter_uncharge(struct page_counter *counter, unsigned long nr_pages);
void page_counter_set_min(struct page_counter *counter, unsigned long nr_pages);
void page_counter_set_low(struct page_counter *counter, unsigned long nr_pages);
int page_counter_set_max(struct page_counter *counter, unsigned long nr_pages);
int page_counter_memparse(const char *buf, const char *max,
			  unsigned long *nr_pages);

static inline void page_counter_reset_watermark(struct page_counter *counter)
{
	WRITE_ONCE(counter->watermark, page_counter_read(counter));
}

#endif /* _LINUX_PAGE_COUNTER_H */
