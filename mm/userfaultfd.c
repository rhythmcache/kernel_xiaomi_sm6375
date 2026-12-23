// SPDX-License-Identifier: GPL-2.0-only
/*
 *  mm/userfaultfd.c
 *
 *  Copyright (C) 2015  Red Hat, Inc.
 */

#include <linux/mm.h>
#include <linux/sched/signal.h>
#include <linux/pagemap.h>
#include <linux/rmap.h>
#include <linux/swap.h>
#include <linux/swapops.h>
#include <linux/userfaultfd_k.h>
#include <linux/mmu_notifier.h>
#include <linux/hugetlb.h>
#include <linux/shmem_fs.h>
#include <asm/tlbflush.h>
#include "internal.h"

static __always_inline
bool validate_dst_vma(struct vm_area_struct *dst_vma, unsigned long dst_end)
{
	/* Make sure that the dst range is fully within dst_vma. */
	if (dst_end > dst_vma->vm_end)
		return false;

	/*
	 * Check the vma is registered in uffd, this is required to
	 * enforce the VM_MAYWRITE check done at uffd registration
	 * time.
	 */
	if (!dst_vma->vm_userfaultfd_ctx.ctx)
		return false;

	return true;
}

static __always_inline
struct vm_area_struct *find_vma_and_prepare_anon(struct mm_struct *mm,
						 unsigned long addr)
{
	struct vm_area_struct *vma;

	mmap_assert_locked(mm);
	vma = vma_lookup(mm, addr);
	if (!vma)
		vma = ERR_PTR(-ENOENT);
	else if (!(vma->vm_flags & VM_SHARED) &&
		 unlikely(anon_vma_prepare(vma)))
		vma = ERR_PTR(-ENOMEM);

	return vma;
}

#ifdef CONFIG_PER_VMA_LOCK
/*
 * uffd_lock_vma() - Lookup and lock vma corresponding to @address.
 * @mm: mm to search vma in.
 * @address: address that the vma should contain.
 * @trylock: if true, use mmap_read_trylock() on fallback.
 *
 * Should be called without holding mmap_lock.
 *
 * Return: A locked vma containing @address, -ENOENT if no vma is found,
 * -EAGAIN if @trylock is true and mmap_lock is contended, or -ENOMEM if
 * anon_vma couldn't be allocated.
 */
static struct vm_area_struct *uffd_lock_vma(struct mm_struct *mm,
					    unsigned long address,
					    bool trylock)
{
	struct vm_area_struct *vma;

	vma = lock_vma_under_rcu(mm, address);
	if (vma) {
		/*
		 * We know we're going to need to use anon_vma, so check
		 * that early.
		 */
		if (!(vma->vm_flags & VM_SHARED) && unlikely(!vma->anon_vma))
			vma_end_read(vma);
		else
			return vma;
	}

	if (trylock) {
		if (!mmap_read_trylock(mm))
			return ERR_PTR(-EAGAIN);
	} else {
		mmap_read_lock(mm);
	}
	vma = find_vma_and_prepare_anon(mm, address);
	if (!IS_ERR(vma)) {
		/*
		 * We cannot use vma_start_read() as it may fail due to
		 * false locked (see comment in vma_start_read()). We
		 * can avoid that by directly locking vm_lock under
		 * mmap_lock, which guarantees that nobody can lock the
		 * vma for write (vma_start_write()) under us.
		 */
		down_read(&vma->vm_lock->lock);
	}

	mmap_read_unlock(mm);
	return vma;
}

static struct vm_area_struct *uffd_mfill_lock(struct mm_struct *dst_mm,
					      unsigned long dst_start,
					      unsigned long len,
					      bool trylock)
{
	struct vm_area_struct *dst_vma;

	dst_vma = uffd_lock_vma(dst_mm, dst_start, trylock);
	if (IS_ERR(dst_vma) || validate_dst_vma(dst_vma, dst_start + len))
		return dst_vma;

	vma_end_read(dst_vma);
	return ERR_PTR(-ENOENT);
}

static void uffd_mfill_unlock(struct vm_area_struct *vma)
{
	vma_end_read(vma);
}

static inline bool uffd_vma_is_contended(struct mm_struct *mm,
					 struct vm_area_struct *vma)
{
	return rwsem_is_contended(&vma->vm_lock->lock);
}

#else

static struct vm_area_struct *uffd_mfill_lock(struct mm_struct *dst_mm,
					      unsigned long dst_start,
					      unsigned long len,
					      bool trylock)
{
	struct vm_area_struct *dst_vma;

	if (trylock) {
		if (!mmap_read_trylock(dst_mm))
			return ERR_PTR(-EAGAIN);
	} else {
		mmap_read_lock(dst_mm);
	}
	dst_vma = find_vma_and_prepare_anon(dst_mm, dst_start);
	if (IS_ERR(dst_vma))
		goto out_unlock;

	if (validate_dst_vma(dst_vma, dst_start + len))
		return dst_vma;

	dst_vma = ERR_PTR(-ENOENT);
out_unlock:
	mmap_read_unlock(dst_mm);
	return dst_vma;
}

static void uffd_mfill_unlock(struct vm_area_struct *vma)
{
	mmap_read_unlock(vma->vm_mm);
}

static inline bool uffd_vma_is_contended(struct mm_struct *mm,
					 struct vm_area_struct *vma)
{
	return mmap_lock_is_contended(mm);
}
#endif

/*
 * Install PTEs, to map dst_addr (within dst_vma) to page.
 *
 * This function handles both MCOPY_ATOMIC_NORMAL and _CONTINUE for both shmem
 * and anon, and for both shared and private VMAs.
 */
int mfill_atomic_install_pte(struct mm_struct *dst_mm, pmd_t *dst_pmd,
			     struct vm_area_struct *dst_vma,
			     unsigned long dst_addr, struct page *page,
			     bool newly_allocated, struct mem_cgroup *memcg)
{
	int ret;
	pte_t _dst_pte, *dst_pte;
	bool writable = dst_vma->vm_flags & VM_WRITE;
	bool vm_shared = dst_vma->vm_flags & VM_SHARED;
	bool page_in_cache = page_mapping(page);
	spinlock_t *ptl;
	struct inode *inode;
	pgoff_t offset, max_off;

	_dst_pte = mk_pte(page, dst_vma->vm_page_prot);
	if (page_in_cache && !vm_shared)
		writable = false;
	if (writable || !page_in_cache)
		_dst_pte = pte_mkdirty(_dst_pte);
	if (writable)
		_dst_pte = pte_mkwrite(_dst_pte);

	dst_pte = pte_offset_map_lock(dst_mm, dst_pmd, dst_addr, &ptl);

	if (vma_is_shmem(dst_vma)) {
		/* serialize against truncate with the page table lock */
		inode = dst_vma->vm_file->f_inode;
		offset = linear_page_index(dst_vma, dst_addr);
		max_off = DIV_ROUND_UP(i_size_read(inode), PAGE_SIZE);
		ret = -EFAULT;
		if (unlikely(offset >= max_off))
			goto out_unlock;
	}

	ret = -EEXIST;
	if (!pte_none(*dst_pte))
		goto out_unlock;

	if (page_in_cache)
		page_add_file_rmap(page, false);
	else
		page_add_new_anon_rmap(page, dst_vma, dst_addr, false);

	/*
	 * Must happen after rmap, as mm_counter() checks mapping (via
	 * PageAnon()), which is set by __page_set_anon_rmap().
	 */
	inc_mm_counter(dst_mm, mm_counter(page));

	/*
	 * Commit the pending memcg charge before adding the page to the LRU.
	 * The rmap above has set page->mapping, and lrucare=false requires the
	 * page to still be off-LRU.
	 */
	if (memcg)
		mem_cgroup_commit_charge(page, memcg, false, false);

	if (newly_allocated)
		lru_cache_add_active_or_unevictable(page, dst_vma);

	set_pte_at(dst_mm, dst_addr, dst_pte, _dst_pte);

	/* No need to invalidate - it was non-present before */
	update_mmu_cache(dst_vma, dst_addr, dst_pte);
	ret = 0;
out_unlock:
	pte_unmap_unlock(dst_pte, ptl);
	return ret;
}

static int mcopy_atomic_pte(struct mm_struct *dst_mm,
			    pmd_t *dst_pmd,
			    struct vm_area_struct *dst_vma,
			    unsigned long dst_addr,
			    unsigned long src_addr,
			    struct page **pagep)
{
	struct mem_cgroup *memcg;
	void *page_kaddr;
	int ret;
	struct page *page;

	if (!*pagep) {
		ret = -ENOMEM;
		page = alloc_page_vma(GFP_HIGHUSER_MOVABLE, dst_vma, dst_addr);
		if (!page)
			goto out;

		page_kaddr = kmap_atomic(page);
		ret = copy_from_user(page_kaddr,
				     (const void __user *) src_addr,
				     PAGE_SIZE);
		kunmap_atomic(page_kaddr);

		/* fallback to copy_from_user outside mmap_sem */
		if (unlikely(ret)) {
			ret = -ENOENT;
			*pagep = page;
			/* don't free the page */
			goto out;
		}

		flush_dcache_page(page);
	} else {
		page = *pagep;
		*pagep = NULL;
	}

	/*
	 * The memory barrier inside __SetPageUptodate makes sure that
	 * preceeding stores to the page contents become visible before
	 * the set_pte_at() write.
	 */
	__SetPageUptodate(page);

	ret = -ENOMEM;
	if (mem_cgroup_try_charge(page, dst_mm, GFP_KERNEL, &memcg, false))
		goto out_release;

	ret = mfill_atomic_install_pte(dst_mm, dst_pmd, dst_vma, dst_addr,
				       page, true, memcg);
	if (ret) {
		mem_cgroup_cancel_charge(page, memcg, false);
		goto out_release;
	}
out:
	return ret;
out_release:
	put_page(page);
	goto out;
}

static int mfill_zeropage_pte(struct mm_struct *dst_mm,
			      pmd_t *dst_pmd,
			      struct vm_area_struct *dst_vma,
			      unsigned long dst_addr)
{
	pte_t _dst_pte, *dst_pte;
	spinlock_t *ptl;
	int ret;
	pgoff_t offset, max_off;
	struct inode *inode;

	_dst_pte = pte_mkspecial(pfn_pte(my_zero_pfn(dst_addr),
					 dst_vma->vm_page_prot));
	dst_pte = pte_offset_map_lock(dst_mm, dst_pmd, dst_addr, &ptl);
	if (dst_vma->vm_file) {
		/* the shmem MAP_PRIVATE case requires checking the i_size */
		inode = dst_vma->vm_file->f_inode;
		offset = linear_page_index(dst_vma, dst_addr);
		max_off = DIV_ROUND_UP(i_size_read(inode), PAGE_SIZE);
		ret = -EFAULT;
		if (unlikely(offset >= max_off))
			goto out_unlock;
	}
	ret = -EEXIST;
	if (!pte_none(*dst_pte))
		goto out_unlock;
	set_pte_at(dst_mm, dst_addr, dst_pte, _dst_pte);
	/* No need to invalidate - it was non-present before */
	update_mmu_cache(dst_vma, dst_addr, dst_pte);
	ret = 0;
out_unlock:
	pte_unmap_unlock(dst_pte, ptl);
	return ret;
}

/* Handles UFFDIO_CONTINUE for all shmem VMAs (shared or private). */
static int mcontinue_atomic_pte(struct mm_struct *dst_mm,
				pmd_t *dst_pmd,
				struct vm_area_struct *dst_vma,
				unsigned long dst_addr)
{
	struct inode *inode = file_inode(dst_vma->vm_file);
	pgoff_t pgoff = linear_page_index(dst_vma, dst_addr);
	struct page *page;
	int ret;

	ret = shmem_getpage(inode, pgoff, &page, SGP_READ);
	if (ret)
		goto out;
	if (!page) {
		ret = -EFAULT;
		goto out;
	}

	ret = mfill_atomic_install_pte(dst_mm, dst_pmd, dst_vma, dst_addr,
				       page, false, NULL);
	if (ret)
		goto out_release;

	unlock_page(page);
	ret = 0;
out:
	return ret;
out_release:
	unlock_page(page);
	put_page(page);
	goto out;
}

static pmd_t *mm_alloc_pmd(struct mm_struct *mm, unsigned long address)
{
	pgd_t *pgd;
	p4d_t *p4d;
	pud_t *pud;

	pgd = pgd_offset(mm, address);
	p4d = p4d_alloc(mm, pgd, address);
	if (!p4d)
		return NULL;
	pud = pud_alloc(mm, p4d, address);
	if (!pud)
		return NULL;
	/*
	 * Note that we didn't run this because the pmd was
	 * missing, the *pmd may be already established and in
	 * turn it may also be a trans_huge_pmd.
	 */
	return pmd_alloc(mm, pud, address);
}

#ifdef CONFIG_HUGETLB_PAGE
/*
 * __mcopy_atomic processing for HUGETLB vmas.  Note that this routine is
 * called with mmap_sem held, it will release mmap_sem before returning.
 */
static __always_inline ssize_t __mcopy_atomic_hugetlb(struct userfaultfd_ctx *ctx,
					      struct vm_area_struct *dst_vma,
					      unsigned long dst_start,
					      unsigned long src_start,
					      unsigned long len,
					      enum mcopy_atomic_mode mode)
{
	struct mm_struct *dst_mm = dst_vma->vm_mm;
	int vm_alloc_shared = dst_vma->vm_flags & VM_SHARED;
	int vm_shared = dst_vma->vm_flags & VM_SHARED;
	ssize_t err;
	pte_t *dst_pte;
	unsigned long src_addr, dst_addr;
	long copied;
	struct page *page;
	struct hstate *h;
	unsigned long vma_hpagesize;
	pgoff_t idx;
	u32 hash;
	struct address_space *mapping;

	/*
	 * There is no default zero huge page for all huge page sizes as
	 * supported by hugetlb.  A PMD_SIZE huge pages may exist as used
	 * by THP.  Since we can not reliably insert a zero page, this
	 * feature is not supported.
	 */
	if (mode == MCOPY_ATOMIC_ZEROPAGE) {
		up_read(&ctx->map_changing_lock);
		uffd_mfill_unlock(dst_vma);
		return -EINVAL;
	}

	src_addr = src_start;
	dst_addr = dst_start;
	copied = 0;
	page = NULL;
	vma_hpagesize = vma_kernel_pagesize(dst_vma);

	/*
	 * Validate alignment based on huge page size
	 */
	err = -EINVAL;
	if (dst_start & (vma_hpagesize - 1) || len & (vma_hpagesize - 1))
		goto out_unlock;

retry:
	/*
	 * On routine entry dst_vma is set.  If we had to drop the lock and
	 * retry, dst_vma will be set to NULL and we must lookup again.
	 */
	if (!dst_vma) {
		dst_vma = uffd_mfill_lock(dst_mm, dst_start, len, false);
		if (IS_ERR(dst_vma)) {
			err = PTR_ERR(dst_vma);
			goto out;
		}

		err = -ENOENT;
		if (!is_vm_hugetlb_page(dst_vma))
			goto out_unlock_vma;

		err = -EINVAL;
		if (vma_hpagesize != vma_kernel_pagesize(dst_vma))
			goto out_unlock_vma;

		vm_shared = dst_vma->vm_flags & VM_SHARED;

		/*
		 * If memory mappings are changing because of non-cooperative
		 * operation (e.g. mremap) running in parallel, bail out and
		 * request the user to retry later
		 */
		down_read(&ctx->map_changing_lock);
		err = -EAGAIN;
		if (atomic_read(&ctx->mmap_changing))
			goto out_unlock;
	}

	if (WARN_ON(dst_addr & (vma_hpagesize - 1) ||
		    (len - copied) & (vma_hpagesize - 1)))
		goto out_unlock;

	h = hstate_vma(dst_vma);

	while (src_addr < src_start + len) {
		BUG_ON(dst_addr >= dst_start + len);
		VM_BUG_ON(dst_addr & ~huge_page_mask(h));

		/*
		 * Serialize via hugetlb_fault_mutex
		 */
		idx = linear_page_index(dst_vma, dst_addr);
		mapping = dst_vma->vm_file->f_mapping;
		hash = hugetlb_fault_mutex_hash(h, mapping, idx);
		mutex_lock(&hugetlb_fault_mutex_table[hash]);

		err = -ENOMEM;
		dst_pte = huge_pte_alloc(dst_mm, dst_vma, dst_addr, huge_page_size(h));
		if (!dst_pte) {
			mutex_unlock(&hugetlb_fault_mutex_table[hash]);
			goto out_unlock;
		}

		if (mode != MCOPY_ATOMIC_CONTINUE &&
		    !huge_pte_none(huge_ptep_get(dst_pte))) {
			err = -EEXIST;
			mutex_unlock(&hugetlb_fault_mutex_table[hash]);
			goto out_unlock;
		}

		err = hugetlb_mcopy_atomic_pte(dst_mm, dst_pte, dst_vma,
					       dst_addr, src_addr, mode, &page);

		mutex_unlock(&hugetlb_fault_mutex_table[hash]);
		vm_alloc_shared = vm_shared;

		cond_resched();

		if (unlikely(err == -ENOENT)) {
			up_read(&ctx->map_changing_lock);
			uffd_mfill_unlock(dst_vma);
			BUG_ON(!page);

			err = copy_huge_page_from_user(page,
						(const void __user *)src_addr,
						pages_per_huge_page(h), true);
			if (unlikely(err)) {
				err = -EFAULT;
				goto out;
			}

			dst_vma = NULL;
			goto retry;
		} else
			BUG_ON(page);

		if (!err) {
			dst_addr += vma_hpagesize;
			src_addr += vma_hpagesize;
			copied += vma_hpagesize;

			if (fatal_signal_pending(current))
				err = -EINTR;
		}
		if (err)
			break;
	}

out_unlock:
	up_read(&ctx->map_changing_lock);
out_unlock_vma:
	uffd_mfill_unlock(dst_vma);
out:
	if (page) {
		/*
		 * We encountered an error and are about to free a newly
		 * allocated huge page.
		 *
		 * Reservation handling is very subtle, and is different for
		 * private and shared mappings.  See the routine
		 * restore_reserve_on_error for details.  Unfortunately, we
		 * can not call restore_reserve_on_error now as it would
		 * require holding mmap_sem.
		 *
		 * If a reservation for the page existed in the reservation
		 * map of a private mapping, the map was modified to indicate
		 * the reservation was consumed when the page was allocated.
		 * We clear the PagePrivate flag now so that the global
		 * reserve count will not be incremented in free_huge_page.
		 * The reservation map will still indicate the reservation
		 * was consumed and possibly prevent later page allocation.
		 * This is better than leaking a global reservation.  If no
		 * reservation existed, it is still safe to clear PagePrivate
		 * as no adjustments to reservation counts were made during
		 * allocation.
		 *
		 * The reservation map for shared mappings indicates which
		 * pages have reservations.  When a huge page is allocated
		 * for an address with a reservation, no change is made to
		 * the reserve map.  In this case PagePrivate will be set
		 * to indicate that the global reservation count should be
		 * incremented when the page is freed.  This is the desired
		 * behavior.  However, when a huge page is allocated for an
		 * address without a reservation a reservation entry is added
		 * to the reservation map, and PagePrivate will not be set.
		 * When the page is freed, the global reserve count will NOT
		 * be incremented and it will appear as though we have leaked
		 * reserved page.  In this case, set PagePrivate so that the
		 * global reserve count will be incremented to match the
		 * reservation map entry which was created.
		 *
		 * Note that vm_alloc_shared is based on the flags of the vma
		 * for which the page was originally allocated.  dst_vma could
		 * be different or NULL on error.
		 */
		if (vm_alloc_shared)
			SetPagePrivate(page);
		else
			ClearPagePrivate(page);
		put_page(page);
	}
	BUG_ON(copied < 0);
	BUG_ON(err > 0);
	BUG_ON(!copied && !err);
	return copied ? copied : err;
}
#else /* !CONFIG_HUGETLB_PAGE */
/* fail at build time if gcc attempts to use this */
extern ssize_t __mcopy_atomic_hugetlb(struct userfaultfd_ctx *ctx,
				      struct vm_area_struct *dst_vma,
				      unsigned long dst_start,
				      unsigned long src_start,
				      unsigned long len,
				      enum mcopy_atomic_mode mode);
#endif /* CONFIG_HUGETLB_PAGE */

static __always_inline ssize_t mfill_atomic_pte(struct mm_struct *dst_mm,
						pmd_t *dst_pmd,
						struct vm_area_struct *dst_vma,
						unsigned long dst_addr,
						unsigned long src_addr,
						struct page **page,
						enum mcopy_atomic_mode mode)
{
	ssize_t err;

	if (mode == MCOPY_ATOMIC_CONTINUE)
		return mcontinue_atomic_pte(dst_mm, dst_pmd, dst_vma, dst_addr);

	/*
	 * The normal page fault path for a shmem will invoke the
	 * fault, fill the hole in the file and COW it right away. The
	 * result generates plain anonymous memory. So when we are
	 * asked to fill an hole in a MAP_PRIVATE shmem mapping, we'll
	 * generate anonymous memory directly without actually filling
	 * the hole. For the MAP_PRIVATE case the robustness check
	 * only happens in the pagetable (to verify it's still none)
	 * and not in the radix tree.
	 */
	if (!(dst_vma->vm_flags & VM_SHARED)) {
		if (mode == MCOPY_ATOMIC_NORMAL)
			err = mcopy_atomic_pte(dst_mm, dst_pmd, dst_vma,
					       dst_addr, src_addr, page);
		else
			err = mfill_zeropage_pte(dst_mm, dst_pmd,
						 dst_vma, dst_addr);
	} else {
		err = shmem_mfill_atomic_pte(dst_mm, dst_pmd, dst_vma,
					     dst_addr, src_addr,
					     mode != MCOPY_ATOMIC_NORMAL,
					     page);
	}

	return err;
}

static __always_inline ssize_t __mcopy_atomic(struct userfaultfd_ctx *ctx,
					      unsigned long dst_start,
					      unsigned long src_start,
					      unsigned long len,
					      enum mcopy_atomic_mode mcopy_mode,
					      __u64 mode)
{
	struct mm_struct *dst_mm = ctx->mm;
	struct vm_area_struct *dst_vma;
	ssize_t err;
	pmd_t *dst_pmd;
	unsigned long src_addr, dst_addr;
	long copied;
	struct page *page;

	/*
	 * Sanitize the command parameters:
	 */
	BUG_ON(dst_start & ~PAGE_MASK);
	BUG_ON(len & ~PAGE_MASK);

	/* Does the address range wrap, or is the span zero-sized? */
	BUG_ON(src_start + len <= src_start);
	BUG_ON(dst_start + len <= dst_start);

	src_addr = src_start;
	dst_addr = dst_start;
	copied = 0;
	page = NULL;
retry:
	/*
	 * Make sure the vma is not shared, that the dst range is
	 * both valid and fully within a single existing vma.
	 */
	dst_vma = uffd_mfill_lock(dst_mm, dst_start, len,
				  mode & UFFDIO_MODE_MMAP_TRYLOCK);
	if (IS_ERR(dst_vma)) {
		err = PTR_ERR(dst_vma);
		goto out;
	}

	/*
	 * If memory mappings are changing because of non-cooperative
	 * operation (e.g. mremap) running in parallel, bail out and
	 * request the user to retry later
	 */
	down_read(&ctx->map_changing_lock);
	err = -EAGAIN;
	if (atomic_read(&ctx->mmap_changing))
		goto out_unlock;

	err = -EINVAL;
	/*
	 * shmem_zero_setup is invoked in mmap for MAP_ANONYMOUS|MAP_SHARED but
	 * it will overwrite vm_ops, so vma_is_anonymous must return false.
	 */
	if (WARN_ON_ONCE(vma_is_anonymous(dst_vma) &&
	    dst_vma->vm_flags & VM_SHARED))
		goto out_unlock;

	/*
	 * If this is a HUGETLB vma, pass off to appropriate routine
	 */
	if (is_vm_hugetlb_page(dst_vma))
		return __mcopy_atomic_hugetlb(ctx, dst_vma, dst_start,
					       src_start, len, mcopy_mode);

	if (!vma_is_anonymous(dst_vma) && !vma_is_shmem(dst_vma))
		goto out_unlock;
	if (!vma_is_shmem(dst_vma) && mcopy_mode == MCOPY_ATOMIC_CONTINUE)
		goto out_unlock;

	while (src_addr < src_start + len) {
		pmd_t dst_pmdval;

		BUG_ON(dst_addr >= dst_start + len);

		dst_pmd = mm_alloc_pmd(dst_mm, dst_addr);
		if (unlikely(!dst_pmd)) {
			err = -ENOMEM;
			break;
		}

		dst_pmdval = pmd_read_atomic(dst_pmd);
		/*
		 * If the dst_pmd is mapped as THP don't
		 * override it and just be strict.
		 */
		if (unlikely(pmd_trans_huge(dst_pmdval))) {
			err = -EEXIST;
			break;
		}
		if (unlikely(pmd_none(dst_pmdval)) &&
		    unlikely(__pte_alloc(dst_mm, dst_pmd))) {
			err = -ENOMEM;
			break;
		}
		/* If an huge pmd materialized from under us fail */
		if (unlikely(pmd_trans_huge(*dst_pmd))) {
			err = -EFAULT;
			break;
		}

		BUG_ON(pmd_none(*dst_pmd));
		BUG_ON(pmd_trans_huge(*dst_pmd));

		err = mfill_atomic_pte(dst_mm, dst_pmd, dst_vma, dst_addr,
				       src_addr, &page, mcopy_mode);
		cond_resched();

		if (unlikely(err == -ENOENT)) {
			void *page_kaddr;

			/*
			 * Return early due to mmap_lock contention only after
			 * some pages are copied to avoid retrying without making
			 * progress on critical pages.
			 */
			if (copied && uffd_vma_is_contended(dst_mm, dst_vma))
				break;

			up_read(&ctx->map_changing_lock);
			uffd_mfill_unlock(dst_vma);
			BUG_ON(!page);

			page_kaddr = kmap(page);
			err = copy_from_user(page_kaddr,
					     (const void __user *) src_addr,
					     PAGE_SIZE);
			kunmap(page);
			if (unlikely(err)) {
				err = -EFAULT;
				goto out;
			}
			flush_dcache_page(page);
			goto retry;
		} else
			BUG_ON(page);

		if (!err) {
			dst_addr += PAGE_SIZE;
			src_addr += PAGE_SIZE;
			copied += PAGE_SIZE;

			if (fatal_signal_pending(current))
				err = -EINTR;

			if (uffd_vma_is_contended(dst_mm, dst_vma))
				err = -EAGAIN;
		}
		if (err)
			break;
	}

out_unlock:
	up_read(&ctx->map_changing_lock);
	uffd_mfill_unlock(dst_vma);
out:
	if (page)
		put_page(page);
	BUG_ON(copied < 0);
	BUG_ON(err > 0);
	BUG_ON(!copied && !err);
	return copied ? copied : err;
}

ssize_t mcopy_atomic(struct userfaultfd_ctx *ctx, unsigned long dst_start,
		     unsigned long src_start, unsigned long len, __u64 mode)
{
	return __mcopy_atomic(ctx, dst_start, src_start, len,
			      MCOPY_ATOMIC_NORMAL, mode);
}

ssize_t mfill_zeropage(struct userfaultfd_ctx *ctx, unsigned long start,
		       unsigned long len, __u64 mode)
{
	return __mcopy_atomic(ctx, start, 0, len, MCOPY_ATOMIC_ZEROPAGE,
			      mode);
}

ssize_t mcopy_continue(struct userfaultfd_ctx *ctx, unsigned long start,
		       unsigned long len)
{
	return __mcopy_atomic(ctx, start, 0, len, MCOPY_ATOMIC_CONTINUE, 0);
}

static inline void uffd_double_pt_lock(spinlock_t *ptl1, spinlock_t *ptl2)
{
	if (ptl1 > ptl2) {
		spinlock_t *tmp = ptl1;

		ptl1 = ptl2;
		ptl2 = tmp;
	}
	spin_lock(ptl1);
	if (ptl1 != ptl2)
		spin_lock_nested(ptl2, SINGLE_DEPTH_NESTING);
	else
		__acquire(ptl2);
}

static inline void uffd_double_pt_unlock(spinlock_t *ptl1, spinlock_t *ptl2)
{
	spin_unlock(ptl1);
	if (ptl1 != ptl2)
		spin_unlock(ptl2);
	else
		__release(ptl2);
}

static inline bool vma_move_compatible(struct vm_area_struct *vma)
{
	return !(vma->vm_flags & (VM_PFNMAP | VM_IO | VM_HUGETLB | VM_MIXEDMAP));
}

static int validate_move_areas(struct userfaultfd_ctx *ctx,
			       struct vm_area_struct *src_vma,
			       struct vm_area_struct *dst_vma)
{
	if ((src_vma->vm_flags & VM_ACCESS_FLAGS) !=
	    (dst_vma->vm_flags & VM_ACCESS_FLAGS))
		return -EINVAL;

	if (pgprot_val(src_vma->vm_page_prot) != pgprot_val(dst_vma->vm_page_prot))
		return -EINVAL;

	if ((src_vma->vm_flags & VM_LOCKED) != (dst_vma->vm_flags & VM_LOCKED))
		return -EINVAL;

	if (!(src_vma->vm_flags & VM_WRITE))
		return -EINVAL;

	if (!vma_move_compatible(src_vma) || !vma_move_compatible(dst_vma))
		return -EINVAL;

	if (!dst_vma->vm_userfaultfd_ctx.ctx ||
	    dst_vma->vm_userfaultfd_ctx.ctx != ctx)
		return -EINVAL;

	if (!vma_is_anonymous(src_vma) || !vma_is_anonymous(dst_vma))
		return -EINVAL;

	return 0;
}

static pmd_t *move_find_pmd(struct mm_struct *mm, unsigned long address)
{
	pgd_t *pgd;
	p4d_t *p4d;
	pud_t *pud;
	pmd_t *pmd;

	pgd = pgd_offset(mm, address);
	if (!pgd_present(*pgd))
		return NULL;

	p4d = p4d_offset(pgd, address);
	if (!p4d_present(*p4d))
		return NULL;

	pud = pud_offset(p4d, address);
	if (!pud_present(*pud))
		return NULL;

	pmd = pmd_offset(pud, address);
	if (pmd_none(*pmd))
		return NULL;

	return pmd;
}

static __always_inline
int find_vmas_mm_locked(struct mm_struct *mm,
			unsigned long dst_start,
			unsigned long src_start,
			struct vm_area_struct **dst_vmap,
			struct vm_area_struct **src_vmap)
{
	struct vm_area_struct *vma;

	mmap_assert_locked(mm);
	vma = find_vma_and_prepare_anon(mm, dst_start);
	if (IS_ERR(vma))
		return PTR_ERR(vma);

	*dst_vmap = vma;
	/* Skip finding src_vma if src_start is in dst_vma */
	if (src_start >= vma->vm_start && src_start < vma->vm_end)
		goto out_success;

	vma = vma_lookup(mm, src_start);
	if (!vma)
		return -ENOENT;
out_success:
	*src_vmap = vma;
	return 0;
}

#ifdef CONFIG_PER_VMA_LOCK
static int uffd_move_lock(struct mm_struct *mm,
			  unsigned long dst_start,
			  unsigned long src_start,
			  struct vm_area_struct **dst_vmap,
			  struct vm_area_struct **src_vmap)
{
	struct vm_area_struct *vma;
	int err;

	vma = uffd_lock_vma(mm, dst_start, false);
	if (IS_ERR(vma))
		return PTR_ERR(vma);

	*dst_vmap = vma;
	/*
	 * Skip finding src_vma if src_start is in dst_vma. This also ensures
	 * that we don't lock the same vma twice.
	 */
	if (src_start >= vma->vm_start && src_start < vma->vm_end) {
		*src_vmap = vma;
		return 0;
	}

	/*
	 * Using uffd_lock_vma() to get src_vma can lead to following deadlock:
	 *
	 * Thread1				Thread2
	 * -------				-------
	 * vma_start_read(dst_vma)
	 *					mmap_write_lock(mm)
	 *					vma_start_write(src_vma)
	 * vma_start_read(src_vma)
	 * mmap_read_lock(mm)
	 *					vma_start_write(dst_vma)
	 */
	*src_vmap = lock_vma_under_rcu(mm, src_start);
	if (likely(*src_vmap))
		return 0;

	/* Undo any locking and retry in mmap_lock critical section */
	vma_end_read(*dst_vmap);

	mmap_read_lock(mm);
	err = find_vmas_mm_locked(mm, dst_start, src_start, dst_vmap, src_vmap);
	if (!err) {
		/*
		 * See comment in uffd_lock_vma() as to why not using
		 * vma_start_read() here.
		 */
		down_read(&(*dst_vmap)->vm_lock->lock);
		if (*dst_vmap != *src_vmap)
			down_read_nested(&(*src_vmap)->vm_lock->lock,
					 SINGLE_DEPTH_NESTING);
	}
	mmap_read_unlock(mm);
	return err;
}

static void uffd_move_unlock(struct vm_area_struct *dst_vma,
			     struct vm_area_struct *src_vma)
{
	vma_end_read(src_vma);
	if (src_vma != dst_vma)
		vma_end_read(dst_vma);
}

#else

static int uffd_move_lock(struct mm_struct *mm,
			  unsigned long dst_start,
			  unsigned long src_start,
			  struct vm_area_struct **dst_vmap,
			  struct vm_area_struct **src_vmap)
{
	int err;

	mmap_read_lock(mm);
	err = find_vmas_mm_locked(mm, dst_start, src_start, dst_vmap, src_vmap);
	if (err)
		mmap_read_unlock(mm);
	return err;
}

static void uffd_move_unlock(struct vm_area_struct *dst_vma,
			     struct vm_area_struct *src_vma)
{
	mmap_assert_locked(src_vma->vm_mm);
	mmap_read_unlock(dst_vma->vm_mm);
}
#endif

#ifdef CONFIG_SWAP
/*
 * Move a non-present src PTE to dst_pte. Adapted from mainline
 * (linux-6.12.y) move_swap_pte(), including Barry Song's swapcache
 * fix (c50f8e6053b0) and Kairui Song's race fix (0ea148a79919):
 * a swapped-out page may still sit in the swap cache, in
 * which case its anon rmap (mapping + index) must follow the PTE
 * to dst, otherwise a later swapin at dst faults in a page whose
 * index still names src.
 *
 * Called with dst_pte/src_pte mapped but neither PT lock held;
 * the (lockless) peek in move_pages() only dispatches here, and
 * everything is revalidated under the PT locks. si (from
 * get_swap_device()) is held only within one retry iteration,
 * from classification to commit, and is always dropped before
 * sleeping (lock_page()/migration_entry_wait()), since it pins
 * an RCU read critical section. Returns 0 on success (PT locks
 * dropped, PTEs still mapped for the caller to unmap) or a
 * negative errno.
 */
static int move_swap_pte(struct mm_struct *mm, struct vm_area_struct *dst_vma,
			 unsigned long dst_addr, unsigned long src_addr,
			 pmd_t *src_pmd, pmd_t *dst_pmd,
			 pte_t *dst_pte, pte_t *src_pte)
{
	spinlock_t *dst_ptl = pte_lockptr(mm, dst_pmd);
	spinlock_t *src_ptl = pte_lockptr(mm, src_pmd);
	struct swap_info_struct *si = NULL;
	struct page *page = NULL;
	bool page_locked = false;
	swp_entry_t entry;
	pte_t orig_dst_pte, orig_src_pte, moved_pte;
	int err = 0;

retry:
	/* Snapshot under the PT locks; revalidated again at commit. */
	uffd_double_pt_lock(dst_ptl, src_ptl);
	orig_dst_pte = *dst_pte;
	orig_src_pte = *src_pte;
	uffd_double_pt_unlock(dst_ptl, src_ptl);

	if (!pte_none(orig_dst_pte)) {
		err = -EEXIST;
		goto out;
	}
	if (pte_none(orig_src_pte)) {
		err = -ENOENT;
		goto out;
	}
	if (pte_present(orig_src_pte)) {
		/* Swapped in under us; let the caller retry via the
		 * present-page path. */
		err = -EAGAIN;
		goto out;
	}

	entry = pte_to_swp_entry(orig_src_pte);
	if (is_migration_entry(entry)) {
		if (si) {
			put_swap_device(si);
			si = NULL;
		}
		if (page_locked) {
			unlock_page(page);
			page_locked = false;
		}
		migration_entry_wait(mm, src_pmd, src_addr);
		goto retry;
	}
	if (non_swap_entry(entry) || is_device_private_entry(entry) ||
	    is_hwpoison_entry(entry)) {
		err = -EFAULT;
		goto out;
	}
	/* Test on the raw PTE: pte_to_swp_entry() strips the bit. */
	if (!pte_swp_exclusive(orig_src_pte)) {
		err = -EBUSY;
		goto out;
	}

	si = get_swap_device(entry);
	if (!si) {
		/* Entry's device is being swapped off / is invalid. */
		err = -EAGAIN;
		goto out;
	}

	if (!page)
		page = find_get_page(swap_address_space(entry),
				     swp_offset(entry));

	if (page && !page_locked) {
		if (PageTransCompound(page)) {
			/* Splitting a swapcache THP fails in
			 * mainline too; not supported. */
			err = -EBUSY;
			goto out;
		}
		if (!trylock_page(page)) {
			/* Drop the RCU section (si) before
			 * sleeping on the page lock. The page
			 * reference keeps it alive meanwhile. */
			put_swap_device(si);
			si = NULL;
			lock_page(page);
			page_locked = true;
			goto retry;
		}
		page_locked = true;
	}

	if (page) {
		/*
		 * Locked: verify this is still the swapcache folio
		 * for entry. A lockless lookup can return a folio
		 * that has since been swapped in, freed and whose
		 * entry was reused for a different folio, while the
		 * src PTE happens to hold the same entry bits again.
		 */
		if (!PageSwapCache(page) ||
		    page_private(page) != entry.val) {
			err = -EAGAIN;
			goto out;
		}
		if (PageKsm(page)) {
			/* 5.4 page_move_anon_rmap() BUG_ONs on KSM;
			 * an exclusive entry should never be KSM. */
			err = -EBUSY;
			goto out;
		}
	}

	uffd_double_pt_lock(dst_ptl, src_ptl);
	if (!pte_same(*src_pte, orig_src_pte) ||
	    !pte_same(*dst_pte, orig_dst_pte)) {
		uffd_double_pt_unlock(dst_ptl, src_ptl);
		err = -EAGAIN;
		goto out;
	}

	if (page && PageAnon(page)) {
		page_move_anon_rmap(page, dst_vma);
		page->index = linear_page_index(dst_vma, dst_addr);
	} else if (!page &&
		   (READ_ONCE(si->swap_map[swp_offset(entry)]) &
		    SWAP_HAS_CACHE)) {
		/*
		 * No folio was found above, but one was added to
		 * the swap cache after that lookup (swapin +
		 * swapout again on the same entry). Holding the
		 * PT locks here is what makes this reliable: the
		 * swapout path sets SWAP_HAS_CACHE (get_swap_page())
		 * before installing this same swap PTE under the
		 * PT lock, so we cannot miss it. Return -EAGAIN so
		 * the caller retries without spinning here; out:
		 * will release si.
		 */
		uffd_double_pt_unlock(dst_ptl, src_ptl);
		err = -EAGAIN;
		goto out;
	}

	moved_pte = ptep_get_and_clear(mm, src_addr, src_pte);
	set_pte_at(mm, dst_addr, dst_pte, moved_pte);
	uffd_double_pt_unlock(dst_ptl, src_ptl);
	err = 0;
out:
	if (page_locked)
		unlock_page(page);
	if (page)
		put_page(page);
	if (si)
		put_swap_device(si);
	return err;
}
#else /* !CONFIG_SWAP */
static int move_swap_pte(struct mm_struct *mm, struct vm_area_struct *dst_vma,
			 unsigned long dst_addr, unsigned long src_addr,
			 pmd_t *src_pmd, pmd_t *dst_pmd,
			 pte_t *dst_pte, pte_t *src_pte)
{
	return -EBUSY;
}
#endif /* CONFIG_SWAP */

ssize_t move_pages(struct userfaultfd_ctx *ctx, unsigned long dst_start,
		   unsigned long src_start, unsigned long len, __u64 mode)
{
	struct mm_struct *mm = ctx->mm;
	struct vm_area_struct *dst_vma, *src_vma;
	struct mmu_notifier_range range;
	unsigned long dst_addr, src_addr;
	ssize_t moved = 0, err = -EINVAL;

	BUG_ON(dst_start & ~PAGE_MASK);
	BUG_ON(src_start & ~PAGE_MASK);
	BUG_ON(len & ~PAGE_MASK);
	BUG_ON(dst_start + len <= dst_start);
	BUG_ON(src_start + len <= src_start);

	err = uffd_move_lock(mm, dst_start, src_start, &dst_vma, &src_vma);
	if (err)
		return err;

	/* Re-check after taking map_changing_lock */
	err = -EAGAIN;
	down_read(&ctx->map_changing_lock);
	if (unlikely(atomic_read(&ctx->mmap_changing)))
		goto out_unlock;

	err = -ENOENT;
	if (dst_start < dst_vma->vm_start || dst_start + len > dst_vma->vm_end ||
	    src_start < src_vma->vm_start || src_start + len > src_vma->vm_end)
		goto out_unlock;

	err = validate_move_areas(ctx, src_vma, dst_vma);
	if (err)
		goto out_unlock;

	err = 0;
	mmu_notifier_range_init(&range, MMU_NOTIFY_CLEAR, 0, src_vma, mm,
				src_start, src_start + len);
	mmu_notifier_invalidate_range_start(&range);
	for (dst_addr = dst_start, src_addr = src_start;
	     src_addr < src_start + len;
	     dst_addr += PAGE_SIZE, src_addr += PAGE_SIZE) {
		pmd_t *dst_pmd, *src_pmd;
		pmd_t src_pmdval;
		pte_t *dst_pte = NULL, *src_pte = NULL;
		spinlock_t *dst_ptl, *src_ptl;
		pte_t orig_dst_pte, orig_src_pte, moved_pte;
		pte_t src_page_pte = __pte(0);
		struct page *src_page = NULL;
		struct anon_vma *src_anon_vma = NULL;
		bool copied = false;

retry:
		if (fatal_signal_pending(current)) {
			err = -EINTR;
			goto out_unmap;
		}

		dst_pmd = mm_alloc_pmd(mm, dst_addr);
		if (unlikely(!dst_pmd)) {
			err = -ENOMEM;
			goto out_unmap;
		}
		if (unlikely(pmd_none(*dst_pmd)) && unlikely(__pte_alloc(mm, dst_pmd))) {
			err = -ENOMEM;
			goto out_unmap;
		}
		if (unlikely(pmd_trans_huge(*dst_pmd) || !pmd_present(*dst_pmd))) {
			err = -EEXIST;
			goto out_unmap;
		}

		src_pmd = move_find_pmd(mm, src_addr);
		src_pmdval = src_pmd ? READ_ONCE(*src_pmd) : __pmd(0);
		if (pmd_none(src_pmdval)) {
			if (mode & UFFDIO_MOVE_MODE_ALLOW_SRC_HOLES) {
				copied = true;
				goto out_unmap;
			}
			err = -ENOENT;
			goto out_unmap;
		}
		if (unlikely(!pmd_present(src_pmdval))) {
			err = -EAGAIN;
			goto out_unmap;
		}
		if (unlikely(pmd_trans_huge(src_pmdval))) {
			err = -EBUSY;
			goto out_unmap;
		}

		dst_pte = pte_offset_map(dst_pmd, dst_addr);
		src_pte = pte_offset_map(src_pmd, src_addr);
		if (!dst_pte || !src_pte) {
			err = -EFAULT;
			goto out_unmap;
		}

		/*
		 * Dispatch non-present src PTEs to move_swap_pte()
		 * before taking the PT locks here; it revalidates
		 * everything under the locks itself, and must do the
		 * swapcache lookup/lock without them. This peek is
		 * only a hint: a racing swapin/swapout between here
		 * and the locked checks below surfaces as -EAGAIN
		 * from move_swap_pte() or the !pte_present fallback.
		 */
		orig_src_pte = *src_pte;
		if (!pte_none(orig_src_pte) && !pte_present(orig_src_pte)) {
			if (src_page) {
				err = -EAGAIN;
				goto out_unmap;
			}
			err = move_swap_pte(mm, dst_vma, dst_addr, src_addr,
					    src_pmd, dst_pmd, dst_pte, src_pte);
			if (!err)
				copied = true;
			else if (err == -ENOENT &&
				 (mode & UFFDIO_MOVE_MODE_ALLOW_SRC_HOLES))
				/* src was zapped between peek and snapshot */
				copied = true;
			goto out_unmap;
		}

		dst_ptl = pte_lockptr(mm, dst_pmd);
		src_ptl = pte_lockptr(mm, src_pmd);
		uffd_double_pt_lock(dst_ptl, src_ptl);

		orig_dst_pte = *dst_pte;
		orig_src_pte = *src_pte;

		if (!pte_none(orig_dst_pte)) {
			err = -EEXIST;
			goto out_unlock_pt;
		}
		if (pte_none(orig_src_pte)) {
			if (mode & UFFDIO_MOVE_MODE_ALLOW_SRC_HOLES) {
				copied = true;
				goto out_unlock_pt;
			}
			err = -ENOENT;
			goto out_unlock_pt;
		}
		if (!pte_present(orig_src_pte)) {
			/*
			 * Unreachable via the peek dispatch above unless
			 * the PTE became a swap entry between the peek
			 * and taking the PT locks. Retryable, unlike a
			 * genuinely shared/exclusive-violating page.
			 */
			err = -EAGAIN;
			goto out_unlock_pt;
		}

		if (src_page && unlikely(!pte_same(src_page_pte, orig_src_pte))) {
			err = -EAGAIN;
			goto out_unlock_pt;
		}

		if (is_zero_pfn(pte_pfn(orig_src_pte))) {
			pte_t zero_pte;

			ptep_clear_flush(src_vma, src_addr, src_pte);
			zero_pte = pte_mkspecial(pfn_pte(my_zero_pfn(dst_addr),
							 dst_vma->vm_page_prot));
			set_pte_at(mm, dst_addr, dst_pte, zero_pte);
			update_mmu_cache(dst_vma, dst_addr, dst_pte);
			copied = true;
			goto out_unlock_pt;
		}

		if (!src_page) {
			struct page *page = vm_normal_page(src_vma, src_addr,
							   orig_src_pte);

			if (!page) {
				err = -EBUSY;
				goto out_unlock_pt;
			}
			get_page(page);
			src_page = page;
			src_page_pte = orig_src_pte;
			if (!trylock_page(src_page)) {
				uffd_double_pt_unlock(dst_ptl, src_ptl);
				pte_unmap(src_pte);
				pte_unmap(dst_pte);
				src_pte = dst_pte = NULL;
				lock_page(src_page);
				goto retry;
			}
		}

		/* Pairs with the barrier in page_try_share_anon_rmap(). */
		if (IS_ENABLED(CONFIG_HAVE_FAST_GUP))
			smp_rmb();
		if (PageTransCompound(src_page) || !PageAnon(src_page) ||
		    PageKsm(src_page) || !PageAnonExclusive(src_page) ||
		    page_mapcount(src_page) != 1 ||
		    page_maybe_dma_pinned(src_page)) {
			err = -EBUSY;
			goto out_unlock_pt;
		}

		if (!src_anon_vma) {
			/*
			 * page_referenced() walks the anon_vma chain without
			 * the page lock. Serialize against it with the
			 * anon_vma write lock.
			 */
			src_anon_vma = page_get_anon_vma(src_page);
			if (!src_anon_vma) {
				err = -EAGAIN;
				goto out_unlock_pt;
			}
			if (!anon_vma_trylock_write(src_anon_vma)) {
				uffd_double_pt_unlock(dst_ptl, src_ptl);
				pte_unmap(src_pte);
				pte_unmap(dst_pte);
				src_pte = dst_pte = NULL;
				anon_vma_lock_write(src_anon_vma);
				goto retry;
			}
		}

		/*
		 * Clear and flush the source PTE before checking for a
		 * concurrent GUP-fast pin, so we can restore it if pinned
		 * (a pin attempted after the clear fails on the missing PTE;
		 * flushing here ensures no stale TLB entry remains before
		 * the page can appear at dst).
		 */
		moved_pte = ptep_get_and_clear(mm, src_addr, src_pte);
		flush_tlb_page(src_vma, src_addr);
		/* Paired with smp_mb__after_atomic() in try_grab_compound_head(). */
		if (IS_ENABLED(CONFIG_HAVE_FAST_GUP))
			smp_mb();
		if (page_maybe_dma_pinned(src_page)) {
			/* Page got pinned from under us: put the PTE back. */
			set_pte_at(mm, src_addr, src_pte, moved_pte);
			err = -EBUSY;
			goto out_unlock_pt;
		}
		page_move_anon_rmap(src_page, dst_vma);
		src_page->index = linear_page_index(dst_vma, dst_addr);
		set_pte_at(mm, dst_addr, dst_pte, moved_pte);
		update_mmu_cache(dst_vma, dst_addr, dst_pte);
		copied = true;

out_unlock_pt:
		uffd_double_pt_unlock(dst_ptl, src_ptl);
out_unmap:
		if (src_anon_vma) {
			anon_vma_unlock_write(src_anon_vma);
			put_anon_vma(src_anon_vma);
		}
		if (src_page) {
			unlock_page(src_page);
			put_page(src_page);
		}
		if (src_pte)
			pte_unmap(src_pte);
		if (dst_pte)
			pte_unmap(dst_pte);

		if (copied) {
			moved += PAGE_SIZE;
			continue;
		}

		if (!err)
			err = -EFAULT;
		break;
	}
	mmu_notifier_invalidate_range_end(&range);

out_unlock:
	up_read(&ctx->map_changing_lock);
	uffd_move_unlock(dst_vma, src_vma);
	return moved ? moved : err;
}
