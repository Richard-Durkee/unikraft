/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/*
 * Counters for the kernel paths a program pays for without calling them:
 * page faults and system calls.  Times are in ticks of the CPU's counter
 * (CNTVCT_EL0 on arm64, the TSC on x86_64), which every reader here takes
 * without trapping; uk_perfstat_freq() converts them.
 *
 * Everything compiles away without CONFIG_LIBUKPERFSTAT.  The counters
 * are plain integers: they are only written with IRQs masked (faults) or
 * by one vCPU at a time (system calls, the cooperative scheduler), and a
 * fault taken during a system call touches other fields than the call.
 */

#ifndef __UK_PERFSTAT_H__
#define __UK_PERFSTAT_H__

#include <uk/config.h>
#include <uk/arch/types.h>
#include <uk/essentials.h>

#ifdef __cplusplus
extern "C" {
#endif

#if CONFIG_LIBUKPERFSTAT

#define UK_PERFSTAT_NR_SYSCALLS 512

struct uk_perfstat {
	/* Page fault exceptions, the whole event dispatch */
	__u64 pf_count;
	__u64 pf_ticks;
	/* ... of those, taken while a system call ran (kernel copies) */
	__u64 pf_sys_count;
	__u64 pf_sys_ticks;
	/* Copy-on-write faults on snapshot pages */
	__u64 cow_count;
	__u64 cow_ticks;
	/* Faults that reached ukvmem's handler */
	__u64 vmem_count;
	__u64 vmem_ticks;
	/* ... of those, anonymous demand faults */
	__u64 anon_count;
	__u64 anon_pages;
	__u64 anon_ticks;
	__u64 anon_alloc_ticks;
	__u64 anon_zero_ticks;
	/* Binary system calls; off-CPU is time the calling thread was
	 * switched out (blocked, or yielded to another thread)
	 */
	__u64 sys_count;
	__u64 sys_ticks;
	__u64 sys_offcpu_ticks;
	__u32 sys_nr_count[UK_PERFSTAT_NR_SYSCALLS];
	__u64 sys_nr_ticks[UK_PERFSTAT_NR_SYSCALLS];
	__u64 sys_nr_offcpu_ticks[UK_PERFSTAT_NR_SYSCALLS];
	/* Scheduler: thread switches and time on the idle thread */
	__u64 sched_switches;
	__u64 idle_ticks;
};

extern struct uk_perfstat uk_perfstat;

/* Set once the counters' pages are writable (uk_perfstat_touch()) */
extern int uk_perfstat_on;

/* Added to the counter, so that ticks keep counting up across a snapshot
 * restore on a CPU whose counter is behind (uk_perfstat_rebase())
 */
extern __u64 uk_perfstat_tick_offset;

static inline __u64 uk_perfstat_now(void)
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
	return v + uk_perfstat_tick_offset;
}

/* The counter jumped by @delta ticks (a restore): hide the jump */
static inline void uk_perfstat_rebase(__s64 delta)
{
	uk_perfstat_tick_offset -= (__u64)delta;
}

#define uk_perfstat_add(field, v)					\
	do {								\
		if (uk_perfstat_on)					\
			uk_perfstat.field += (v);			\
	} while (0)
#define uk_perfstat_inc(field)		uk_perfstat_add(field, 1)

/* Write to every page of the counters, from a context that may take a
 * fault.  The fault handlers update them, and a platform whose writable
 * pages start out copy-on-write (Hyperlight) cannot take a nested fault
 * in its handler: call this at boot and after each snapshot restore.
 */
void uk_perfstat_touch(void);

/* Record a finished system call */
void uk_perfstat_syscall(long nr, __u64 ticks, __u64 offcpu_ticks);

/* Print the counters gained since the last call, on one line */
void uk_perfstat_print_delta(void);

/* Print the totals, with the system calls that took longest */
void uk_perfstat_print(void);

/* Where the lines go; the default prints with uk_pr_info().  A platform
 * with a better channel to the host overrides it.
 */
void uk_perfstat_write(const char *buf, __sz len);

#else /* !CONFIG_LIBUKPERFSTAT */

#define uk_perfstat_now()		0
#define uk_perfstat_add(field, v)	do { } while (0)
#define uk_perfstat_inc(field)		do { } while (0)

#endif /* !CONFIG_LIBUKPERFSTAT */

#ifdef __cplusplus
}
#endif

#endif /* __UK_PERFSTAT_H__ */
