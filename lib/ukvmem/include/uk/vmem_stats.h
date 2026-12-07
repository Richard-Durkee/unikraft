/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/*
 * Counters for the page faults ukvmem handles: how many, the pages they
 * mapped, and the time from the handler's start to the mapping.  Compiled
 * in with CONFIG_LIBUKVMEM_STATS and off until uk_vmem_stats_start(): off,
 * a fault pays one load and a branch.  Faults another handler takes first
 * (or that fail) are not counted.
 *
 * Times are in ticks of the CPU's counter (CNTVCT_EL0 on arm64, the TSC on
 * x86_64); whoever reads the counters converts them.  The counters are
 * written by the fault handler, one CPU at a time: a platform whose
 * writable pages can start out copy-on-write must make the counters'
 * pages writable before a fault can count into them.
 */

#ifndef __UK_VMEM_STATS_H__
#define __UK_VMEM_STATS_H__

#include <uk/config.h>
#include <uk/arch/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#if CONFIG_LIBUKVMEM_STATS

struct uk_vmem_stats {
	__u64 faults;
	__u64 pages;
	__u64 ticks;
};

extern struct uk_vmem_stats uk_vmem_stats;

/* Whether faults are counted */
extern int uk_vmem_stats_enabled;

static inline __u64 uk_vmem_stats_now(void)
{
	__u64 v;

#if defined(__aarch64__)
	__asm__ __volatile__("mrs %0, cntvct_el0" : "=r"(v));
#elif defined(__x86_64__)
	__u32 lo, hi;

	__asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
	v = ((__u64)hi << 32) | lo;
#else
	v = 0;
#endif
	return v;
}

/* Zero the counters and count from here on */
static inline void uk_vmem_stats_start(void)
{
	uk_vmem_stats.faults = 0;
	uk_vmem_stats.pages = 0;
	uk_vmem_stats.ticks = 0;
	uk_vmem_stats_enabled = 1;
}

static inline void uk_vmem_stats_stop(void)
{
	uk_vmem_stats_enabled = 0;
}

#endif /* CONFIG_LIBUKVMEM_STATS */

#ifdef __cplusplus
}
#endif

#endif /* __UK_VMEM_STATS_H__ */
