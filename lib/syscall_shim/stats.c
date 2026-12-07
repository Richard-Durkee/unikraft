/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <string.h>

#include <uk/syscall_stats.h>

struct uk_syscall_stats uk_syscall_stats;
int uk_syscall_stats_enabled;
__u32 uk_syscall_stats_gen;

void uk_syscall_stats_clear(void)
{
	memset(&uk_syscall_stats, 0, sizeof(uk_syscall_stats));
}

void uk_syscall_stats_start(void)
{
	uk_syscall_stats_clear();
	uk_syscall_stats_gen++;
	uk_syscall_stats_enabled = 1;
}

void uk_syscall_stats_stop(void)
{
	uk_syscall_stats_enabled = 0;
}
