/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/*
 * Counters for binary system calls: how many, and how long they took, in
 * total and per system call number.  Compiled in with
 * CONFIG_LIBSYSCALL_SHIM_STATS and off until uk_syscall_stats_start():
 * off, a system call pays one load and a branch.
 *
 * Times are in ticks of the CPU's counter (CNTVCT_EL0 on arm64, the TSC on
 * x86_64), which reads without trapping; whoever reads the counters
 * converts them, knowing the counter's frequency.  The time a call spent
 * switched out (blocked, or yielding to another thread) is not counted;
 * time the CPU spent elsewhere without a thread switch (a hypervisor exit,
 * say) is.
 *
 * The counters are plain integers, written by the thread that made the
 * call: one CPU at a time, as under the cooperative scheduler.
 */

#ifndef __UK_SYSCALL_STATS_H__
#define __UK_SYSCALL_STATS_H__

#include <uk/config.h>
#include <uk/arch/types.h>
#include <uk/essentials.h>

#ifdef __cplusplus
extern "C" {
#endif

#if CONFIG_LIBSYSCALL_SHIM_STATS

/* System call numbers counted one by one; higher ones only in the total */
#define UK_SYSCALL_STATS_NR	512

struct uk_syscall_stats {
	__u64 count;
	__u64 ticks;
	__u64 nr_count[UK_SYSCALL_STATS_NR];
	__u64 nr_ticks[UK_SYSCALL_STATS_NR];
};

extern struct uk_syscall_stats uk_syscall_stats;

/* Whether calls are counted; see uk_syscall_stats_start() */
extern int uk_syscall_stats_enabled;

/* Changes with every start: a call that began before it is not counted */
extern __u32 uk_syscall_stats_gen;

static inline __u64 uk_syscall_stats_now(void)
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

/* Zero the counters and count from here on.  Also after the CPU's counter
 * may have jumped (a snapshot restore): calls in progress are dropped.
 */
void uk_syscall_stats_start(void);

/* Stop counting */
void uk_syscall_stats_stop(void);

/* Zero the counters, as after reading them */
void uk_syscall_stats_clear(void);

#endif /* CONFIG_LIBSYSCALL_SHIM_STATS */

#ifdef __cplusplus
}
#endif

#endif /* __UK_SYSCALL_STATS_H__ */
