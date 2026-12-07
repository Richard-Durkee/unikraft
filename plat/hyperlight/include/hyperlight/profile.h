/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/*
 * Guest counters for the host's profile (CONFIG_HYPERLIGHT_PROFILE): page
 * faults and system calls, sent to the host at the end of each VM entry.
 * Off until the host turns them on; see profile.c.
 */

#ifndef __HYPERLIGHT_PROFILE_H__
#define __HYPERLIGHT_PROFILE_H__

#include <uk/config.h>
#include <uk/arch/types.h>
#include <uk/essentials.h>

#if CONFIG_HYPERLIGHT_PROFILE
#include <uk/vmem_stats.h>

/* Copy-on-write faults on snapshot pages, counted by cow.c's handler */
struct hyperlight_cow_stats {
	__u64 faults;
	__u64 ticks;
};

extern struct hyperlight_cow_stats hyperlight_cow_stats;
extern int hyperlight_profile_on;

static inline __u64 hyperlight_profile_now(void)
{
	return uk_vmem_stats_now();
}

/* Turn the counters on (zeroed) or off */
void hyperlight_profile_set(int on);

/*
 * After a snapshot restore, on the early vectors (see
 * hyperlight_dispatch_prefault()): make the pages the fault handlers count
 * into writable again, and start over.
 */
void hyperlight_profile_restored(void);

/* Send what the counters gained to the host, and zero them */
void hyperlight_profile_report(void);

#else /* !CONFIG_HYPERLIGHT_PROFILE */

static inline void hyperlight_profile_set(int on __unused) {}
static inline void hyperlight_profile_restored(void) {}
static inline void hyperlight_profile_report(void) {}

#endif /* !CONFIG_HYPERLIGHT_PROFILE */

#endif /* __HYPERLIGHT_PROFILE_H__ */
