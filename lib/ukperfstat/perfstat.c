/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <stdio.h>
#include <string.h>

#include <uk/essentials.h>
#include <uk/init.h>
#include <uk/perfstat.h>
#include <uk/print.h>
#if CONFIG_LIBSYSCALL_SHIM
#include <uk/syscall.h>
#endif /* CONFIG_LIBSYSCALL_SHIM */

struct uk_perfstat uk_perfstat;
int uk_perfstat_on;
__u64 uk_perfstat_tick_offset;

/* The counters as of the last uk_perfstat_print_delta() */
static struct uk_perfstat last;
static __u64 last_now;
static __u64 start_now;

__weak void uk_perfstat_write(const char *buf, __sz len)
{
	uk_pr_info("%.*s", (int)len, buf);
}

static __u64 perfstat_freq(void)
{
#if defined(__aarch64__)
	__u64 f;

	__asm__ __volatile__("mrs %0, cntfrq_el0" : "=r"(f));
	return f;
#else
	return 0;	/* unknown: print ticks */
#endif
}

/* Ticks to microseconds; with an unknown frequency, ticks */
static unsigned long long us(__u64 ticks)
{
	__u64 f = perfstat_freq();

	if (!f)
		return ticks;
	/* No overflow below 2^64 / 10^6 ticks: 213 hours at 24 MHz */
	return (unsigned long long)(ticks * 1000000ULL / f);
}

/* "<ms>.<3 digits>" of @ticks into @buf */
static const char *ms(char *buf, __sz len, __u64 ticks)
{
	unsigned long long u = us(ticks);

	snprintf(buf, len, "%llu.%03llu", u / 1000, u % 1000);
	return buf;
}

#define D(f) (uk_perfstat.f - last.f)

void uk_perfstat_print_delta(void)
{
	char line[512];
	char b[10][24];
	__u64 now = uk_perfstat_now();
	int n;

	n = snprintf(line, sizeof(line),
		     "perfstat: wall_ms=%s pf=%llu pf_ms=%s pf_sys=%llu pf_sys_ms=%s cow=%llu cow_ms=%s anon=%llu anon_pages=%llu anon_ms=%s zero_ms=%s alloc_ms=%s sys=%llu sys_ms=%s sys_offcpu_ms=%s idle_ms=%s switches=%llu\n",
		     ms(b[0], sizeof(b[0]), now - last_now),
		     (unsigned long long)D(pf_count),
		     ms(b[1], sizeof(b[1]), D(pf_ticks)),
		     (unsigned long long)D(pf_sys_count),
		     ms(b[2], sizeof(b[2]), D(pf_sys_ticks)),
		     (unsigned long long)D(cow_count),
		     ms(b[3], sizeof(b[3]), D(cow_ticks)),
		     (unsigned long long)D(anon_count),
		     (unsigned long long)D(anon_pages),
		     ms(b[4], sizeof(b[4]), D(anon_ticks)),
		     ms(b[5], sizeof(b[5]), D(anon_zero_ticks)),
		     ms(b[6], sizeof(b[6]), D(anon_alloc_ticks)),
		     (unsigned long long)D(sys_count),
		     ms(b[7], sizeof(b[7]), D(sys_ticks)),
		     ms(b[8], sizeof(b[8]), D(sys_offcpu_ticks)),
		     ms(b[9], sizeof(b[9]), D(idle_ticks)),
		     (unsigned long long)D(sched_switches));
	if (n > 0)
		uk_perfstat_write(line, MIN((__sz)n, sizeof(line) - 1));

	memcpy(&last, &uk_perfstat, sizeof(last));
	last_now = now;
}

static const char *sysname(long nr)
{
#if CONFIG_LIBSYSCALL_SHIM
	const char *s = uk_syscall_name(nr);

	if (s)
		return s;
#endif /* CONFIG_LIBSYSCALL_SHIM */
	(void)nr;
	return "?";
}

void uk_perfstat_print(void)
{
	char line[256];
	char b[4][24];
	unsigned int done[16];
	unsigned int i, j, k;
	int n;

	/* Totals since boot, as a delta from zero */
	memset(&last, 0, sizeof(last));
	last_now = start_now;
	n = snprintf(line, sizeof(line), "perfstat: totals (tick %llu Hz)\n",
		     (unsigned long long)perfstat_freq());
	uk_perfstat_write(line, MIN((__sz)n, sizeof(line) - 1));
	uk_perfstat_print_delta();

	/* The system calls with the most on-CPU time, longest first */
	for (k = 0; k < ARRAY_SIZE(done); k++) {
		__u64 best_t = 0;
		unsigned int best = UK_PERFSTAT_NR_SYSCALLS;

		for (i = 0; i < UK_PERFSTAT_NR_SYSCALLS; i++) {
			__u64 t;

			if (!uk_perfstat.sys_nr_count[i])
				continue;
			for (j = 0; j < k; j++)
				if (done[j] == i)
					break;
			if (j < k)
				continue;
			t = uk_perfstat.sys_nr_ticks[i] -
			    uk_perfstat.sys_nr_offcpu_ticks[i];
			if (best == UK_PERFSTAT_NR_SYSCALLS || t > best_t) {
				best = i;
				best_t = t;
			}
		}
		if (best == UK_PERFSTAT_NR_SYSCALLS)
			break;
		done[k] = best;

		n = snprintf(line, sizeof(line),
			     "perfstat: syscall %u %s count=%u ms=%s offcpu_ms=%s oncpu_ms=%s\n",
			     best, sysname(best),
			     uk_perfstat.sys_nr_count[best],
			     ms(b[0], sizeof(b[0]),
				uk_perfstat.sys_nr_ticks[best]),
			     ms(b[1], sizeof(b[1]),
				uk_perfstat.sys_nr_offcpu_ticks[best]),
			     ms(b[2], sizeof(b[2]), best_t));
		if (n > 0)
			uk_perfstat_write(line,
					  MIN((__sz)n, sizeof(line) - 1));
	}
}

void uk_perfstat_syscall(long nr, __u64 ticks, __u64 offcpu_ticks)
{
	if (!uk_perfstat_on)
		return;
	uk_perfstat.sys_count++;
	uk_perfstat.sys_ticks += ticks;
	uk_perfstat.sys_offcpu_ticks += offcpu_ticks;
	if (nr >= 0 && nr < UK_PERFSTAT_NR_SYSCALLS) {
		uk_perfstat.sys_nr_count[nr]++;
		uk_perfstat.sys_nr_ticks[nr] += ticks;
		uk_perfstat.sys_nr_offcpu_ticks[nr] += offcpu_ticks;
	}
}

void uk_perfstat_touch(void)
{
	__uptr p = (__uptr)&uk_perfstat & ~(__uptr)(__PAGE_SIZE - 1);
	__uptr end = (__uptr)&uk_perfstat + sizeof(uk_perfstat);

	for (; p < end; p += __PAGE_SIZE) {
		__u8 v = *(volatile __u8 *)p;

		*(volatile __u8 *)p = v;
	}
	uk_perfstat_on = 1;
}

static int perfstat_init(struct uk_init_ctx *ictx __unused)
{
	uk_perfstat_touch();
	start_now = uk_perfstat_now();
	last_now = start_now;
	return 0;
}

static void perfstat_term(struct uk_term_ctx *tctx __unused)
{
	uk_perfstat_print();
}

/* Early, so the totals cover the program; its term runs late in the
 * shutdown, after the program's last system call.
 */
uk_early_initcall(perfstat_init, perfstat_term);
