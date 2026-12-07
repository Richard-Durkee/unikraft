/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <stddef.h>
#include <errno.h>

#include <uk/config.h>
#include <uk/assert.h>
#include <uk/vmem/vma_ops.h>
#include <uk/arch/limits.h>
#ifdef CONFIG_LIBUKPAGING
#include <uk/paging.h>
#include <uk/falloc.h>
#endif /* CONFIG_LIBUKPAGING */
#include <uk/isr/string.h>
#include <uk/perfstat.h>

#ifdef CONFIG_LIBUKVMEM_ANON_BASE
static __vaddr_t vma_op_anon_get_base(struct uk_vas *vas __unused,
				      void *data __unused,
				      unsigned long flags __unused)
{
	return CONFIG_LIBUKVMEM_ANON_BASE;
}
#endif /* CONFIG_LIBUKVMEM_ANON_BASE */

/*
 * Zero @len bytes at @ptr, both page-aligned.  This is an ISR source,
 * built without SIMD registers (the fault handler saves only the general
 * ones), and memset_isr() stores a byte at a time: a 4 KiB page took
 * 4096 stores.  On arm64 DC ZVA zeroes a block (64 bytes on most cores)
 * per instruction, without reading the line first; where it is
 * prohibited (DCZID_EL0.DZP), pairs of zero registers are stored.
 */
static inline void anon_zero(void *ptr, __sz len)
{
#if defined(__aarch64__)
	__uptr p = (__uptr)ptr, end = p + len;
	__u64 dczid;

	__asm__ __volatile__("mrs %0, dczid_el0" : "=r"(dczid));
	if (!(dczid & 0x10)) {
		/* DCZID_EL0.BS: log2 of the block size in 4-byte words */
		__sz bs = 4UL << (dczid & 0xf);

		if (!(p & (bs - 1)) && !(len & (bs - 1))) {
			for (; p < end; p += bs)
				__asm__ __volatile__("dc zva, %0"
						     : : "r"(p) : "memory");
			return;
		}
	}
	for (; p < end; p += 64)
		__asm__ __volatile__("stp xzr, xzr, [%0]\n\t"
				     "stp xzr, xzr, [%0, #16]\n\t"
				     "stp xzr, xzr, [%0, #32]\n\t"
				     "stp xzr, xzr, [%0, #48]"
				     : : "r"(p) : "memory");
#elif defined(__x86_64__)
	unsigned long n = len / 8;

	__asm__ __volatile__("rep stosq"
			     : "+D"(ptr), "+c"(n)
			     : "a"(0UL)
			     : "memory");
#else
	memset_isr(ptr, 0, len);
#endif
}

static int vma_op_anon_fault(struct uk_vma *vma, struct uk_vm_fault *fault)
{
	struct uk_pagetable * const pt = vma->vas->pt;
	unsigned long pages = fault->len / UK_PAGING_PAGE_SIZE;
	__paddr_t paddr = UK_PAGING_PADDR_ANY;
	__vaddr_t vaddr;
	int rc;
#if CONFIG_LIBUKPERFSTAT
	__u64 t0 = uk_perfstat_now(), t1, t2 = 0, t3 = 0;
#endif /* CONFIG_LIBUKPERFSTAT */

	UK_ASSERT(UK_PAGING_PAGE_ALIGNED(fault->len));
	UK_ASSERT(fault->len == UK_PAGING_PAGE_Lx_SIZE(fault->level));
	UK_ASSERT(fault->type & UK_VMA_FAULT_NONPRESENT);

	rc = pt->fa->falloc(pt->fa, &paddr, pages, FALLOC_FLAG_ALIGNED);
	if (unlikely(rc))
		return rc;
#if CONFIG_LIBUKPERFSTAT
	t1 = uk_perfstat_now();
#endif /* CONFIG_LIBUKPERFSTAT */

	if (!(vma->flags & UK_VMA_FLAG_UNINITIALIZED)) {
		vaddr = uk_paging_page_kmap(pt, paddr, pages, 0);
		if (unlikely(vaddr == UK_PAGING_VADDR_INV)) {
			pt->fa->ffree(pt->fa, paddr, pages);
			return -ENOMEM;
		}

#if CONFIG_LIBUKPERFSTAT
		t2 = uk_perfstat_now();
#endif /* CONFIG_LIBUKPERFSTAT */
		anon_zero((void *)vaddr, fault->len);
#if CONFIG_LIBUKPERFSTAT
		t3 = uk_perfstat_now();
#endif /* CONFIG_LIBUKPERFSTAT */
		uk_paging_page_kunmap(pt, vaddr, pages, 0);
	}

	fault->paddr = paddr;
#if CONFIG_LIBUKPERFSTAT
	uk_perfstat_inc(anon_count);
	uk_perfstat_add(anon_pages, pages);
	uk_perfstat_add(anon_alloc_ticks, t1 - t0);
	uk_perfstat_add(anon_zero_ticks, t3 - t2);
	uk_perfstat_add(anon_ticks, uk_perfstat_now() - t0);
#endif /* CONFIG_LIBUKPERFSTAT */
	return 0;
}

const struct uk_vma_ops uk_vma_anon_ops = {
#ifdef CONFIG_LIBUKVMEM_ANON_BASE
	.get_base	= vma_op_anon_get_base,
#else /* CONFIG_LIBUKVMEM_ANON_BASE */
	.get_base	= __NULL,
#endif /* !CONFIG_LIBUKVMEM_ANON_BASE */
	.new		= __NULL,
	.destroy	= __NULL,
	.fault		= vma_op_anon_fault,
	.unmap		= uk_vma_op_unmap,	/* default */
	.split		= __NULL,
	.merge		= __NULL,
	.set_attr	= uk_vma_op_set_attr,	/* default */
	.advise		= uk_vma_op_advise,	/* default */
};
