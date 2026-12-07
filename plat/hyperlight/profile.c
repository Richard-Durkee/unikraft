/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/*
 * Guest counters for the host's profile (hluk `--profile=guest`).
 *
 * The kernel counts page faults (copy-on-write faults on snapshot pages
 * here, demand faults in ukvmem) and binary system calls (syscall_shim),
 * and at the end of every VM entry sends what they gained to the host in
 * one GuestProfile host call, then zeroes them.  The host adds them to the
 * entry it was running, so the counts are per entry.
 *
 * Off until the host turns it on: `hyperlight.profile=1` on the command
 * line for a guest it boots, and the last byte of the GetResumeState reply
 * for one it restored (step.c), which also turns it off.  Off, a system
 * call pays a load and a branch, a fault or a thread switch two, and an
 * entry a call that returns at once.
 *
 * The report, all little-endian:
 *
 *   u32 version (1)       u32 number of system call records
 *   u64 demand faults     u64 pages they mapped     u64 their ns
 *   u64 CoW faults        u64 their ns
 *   u64 system calls      u64 their ns (less time switched out)
 *   then per system call number that ran:
 *   u32 number  u64 count  u64 ns  u8 name length  name
 *
 * The records stop where the buffer ends; the totals still count every
 * call.
 *
 * Restores: the fault handlers write the counters, and restore makes every
 * writable page copy-on-write again.  A nested fault in the fault handler
 * is fatal, so hyperlight_dispatch_prefault() has their pages written,
 * while the early vectors (which count nothing) take the faults.  The
 * counters start over then: the CPU's counter of another host, or of the
 * same one later, is not the one the snapshot's times were read on.
 */

#include <string.h>

#include <uk/arch/types.h>
#include <uk/essentials.h>
#include <uk/init.h>
#include <uk/syscall.h>
#include <uk/syscall_stats.h>
#include <uk/vmem_stats.h>

#define UK_LIBPARAM_LIBPREFIX hyperlight
#include <uk/libparam.h>

#include <hyperlight/hcall.h>
#include <hyperlight/profile.h>
#include <hyperlight/time.h>

#define HL_PROFILE_VERSION	1
#define HL_PROFILE_BUF		4096

struct hyperlight_cow_stats hyperlight_cow_stats;
int hyperlight_profile_on;

static int hl_profile_param;
UK_LIBPARAM_PARAM_ALIAS(profile, &hl_profile_param, int,
			"Count page faults and system calls for the host");

/* The report, built here rather than on the dispatch stack */
static __u8 hl_profile_buf[HL_PROFILE_BUF];

/* Write to every page of [start, start + len) */
static void hl_profile_touch(void *start, __sz len)
{
	__uptr p = (__uptr)start & ~(__uptr)(__PAGE_SIZE - 1);
	__uptr end = (__uptr)start + len;

	for (; p < end; p += __PAGE_SIZE) {
		__u8 v = *(volatile __u8 *)p;

		*(volatile __u8 *)p = v;
	}
}

/* The pages the fault handlers count into */
static void hl_profile_touch_fault_counters(void)
{
	hl_profile_touch(&uk_vmem_stats, sizeof(uk_vmem_stats));
	hl_profile_touch(&hyperlight_cow_stats, sizeof(hyperlight_cow_stats));
}

static void hl_profile_start(void)
{
	hl_profile_touch_fault_counters();
	hyperlight_cow_stats.faults = 0;
	hyperlight_cow_stats.ticks = 0;
	uk_vmem_stats_start();
	uk_syscall_stats_start();
	hyperlight_profile_on = 1;
}

void hyperlight_profile_set(int on)
{
	if (on) {
		hl_profile_start();
		return;
	}
	hyperlight_profile_on = 0;
	uk_vmem_stats_stop();
	uk_syscall_stats_stop();
}

void hyperlight_profile_restored(void)
{
	if (hyperlight_profile_on)
		hl_profile_start();
}

static __u8 *hl_put(__u8 *p, const void *v, __sz len)
{
	memcpy(p, v, len);
	return p + len;
}

static __u8 *hl_put_u32(__u8 *p, __u32 v)
{
	return hl_put(p, &v, sizeof(v));
}

static __u8 *hl_put_u64(__u8 *p, __u64 v)
{
	return hl_put(p, &v, sizeof(v));
}

void hyperlight_profile_report(void)
{
	struct uk_vmem_stats vmem;
	struct hyperlight_cow_stats cow;
	__u8 *p, *end = hl_profile_buf + sizeof(hl_profile_buf);
	struct hl_param param;
	__u32 records = 0;
	__s32 ret;
	long nr;

	if (!hyperlight_profile_on || !hl_hcall_ready())
		return;

	/* What the report itself faults in counts for the next one, or
	 * not at all: those are the profiler's own.
	 */
	vmem = uk_vmem_stats;
	cow = hyperlight_cow_stats;
	if (!vmem.faults && !cow.faults && !uk_syscall_stats.count)
		return;

	p = hl_profile_buf + 2 * sizeof(__u32);
	p = hl_put_u64(p, vmem.faults);
	p = hl_put_u64(p, vmem.pages);
	p = hl_put_u64(p, hyperlight_time_ticks_to_ns(vmem.ticks));
	p = hl_put_u64(p, cow.faults);
	p = hl_put_u64(p, hyperlight_time_ticks_to_ns(cow.ticks));
	p = hl_put_u64(p, uk_syscall_stats.count);
	p = hl_put_u64(p, hyperlight_time_ticks_to_ns(uk_syscall_stats.ticks));
	for (nr = 0; nr < UK_SYSCALL_STATS_NR; nr++) {
		const char *name;
		__sz len;

		if (!uk_syscall_stats.nr_count[nr])
			continue;
		name = uk_syscall_name(nr);
		len = name ? MIN(strlen(name), (__sz)255) : 0;
		if ((__sz)(end - p) < sizeof(__u32) + 2 * sizeof(__u64) + 1 + len)
			break;
		p = hl_put_u32(p, (__u32)nr);
		p = hl_put_u64(p, uk_syscall_stats.nr_count[nr]);
		p = hl_put_u64(p, hyperlight_time_ticks_to_ns(
					  uk_syscall_stats.nr_ticks[nr]));
		*p++ = (__u8)len;
		if (len)
			p = hl_put(p, name, len);
		records++;
	}
	hl_put_u32(hl_profile_buf, HL_PROFILE_VERSION);
	hl_put_u32(hl_profile_buf + sizeof(__u32), records);

	uk_vmem_stats.faults = 0;
	uk_vmem_stats.pages = 0;
	uk_vmem_stats.ticks = 0;
	hyperlight_cow_stats.faults = 0;
	hyperlight_cow_stats.ticks = 0;
	uk_syscall_stats_clear();

	param.type = HL_PV_HLVECBYTES;
	param.vec.ptr = hl_profile_buf;
	param.vec.len = (__u32)(p - hl_profile_buf);
	(void)hl_hcall_int("GuestProfile", &param, 1, &ret);
}

static int hl_profile_init(struct uk_init_ctx *ictx __unused)
{
	if (hl_profile_param)
		hyperlight_profile_set(1);
	return 0;
}

uk_early_initcall(hl_profile_init, 0x0);
