/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2024, Unikraft GmbH and The Unikraft Authors. */

/*
 * hostfs — vnode operations for host filesystem pass-through.
 *
 * Every file operation is forwarded to the host via hl_hcall_* functions.
 */

#define _GNU_SOURCE

#include <uk/essentials.h>

#include <errno.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <sys/stat.h>
#include <dirent.h>
#include <fcntl.h>

#include <vfscore/vnode.h>
#include <vfscore/mount.h>
#include <vfscore/uio.h>
#include <vfscore/file.h>

#include <hyperlight/hcall.h>

#include "hostfs.h"

/* ── Helpers ──────────────────────────────────────────────────────── */

/*
 * Whether @name can go to the host: it takes paths as strings, UTF-8,
 * and a host call with any other refuses the whole message.  EILSEQ
 * otherwise, as for a name a filesystem cannot encode.
 */
static int host_name_ok(const char *name)
{
	return hl_utf8_valid((const __u8 *)name, strlen(name)) ? 0 : EILSEQ;
}

/*
 * Build the host-relative path for a child of a directory node.
 * Result is written into `out` (at most `sz` bytes including NUL).
 * Every node's path is built here, whole, from names checked here, so a
 * path that reaches the host is UTF-8 and the one asked for.  Returns 0,
 * EILSEQ, or ENAMETOOLONG for a path that does not fit @sz.
 */
static int build_path(char *out, size_t sz,
		      const struct hostfs_node *dir, const char *name)
{
	int err = host_name_ok(name);
	size_t len;

	if (err)
		return err;
	if (dir->hf_path[0] == '\0') {
		/* Root directory — child is just "name". */
		len = strlcpy(out, name, sz);
	} else {
		int n = snprintf(out, sz, "%s/%s", dir->hf_path, name);

		len = n < 0 ? sz : (size_t)n;
	}
	return len < sz ? 0 : ENAMETOOLONG;
}

/* Little-endian integers in a host reply. */
static __u64 le_get(const __u8 *b, unsigned int n)
{
	__u64 v = 0;

	while (n--)
		v = v << 8 | b[n];
	return v;
}

/*
 * One filesystem host call, for the mount np is on.
 *
 * vfscore makes every one of these holding vnode locks (the file's in
 * vfs_read(), the directory's in a lookup), and with a cooperative
 * scheduler those locks are free of contention only as long as no holder
 * sleeps. A holder parked on the host breaks two things. A process that
 * exits ends its other threads where they stand, and one ended parked here
 * would keep its vnode locked for good, for every process: the platform
 * has such a thread leave its call first (struct hl_ending, step.c). And
 * the last thread of a process closes its files after it has left the
 * scheduler: it cannot wait for a vnode a thread of another process is
 * parked on, and asserts.
 *
 * So a mount whose host answers at once (a host directory, see
 * hostfs_mnt.immediate) is never parked on. Any other mount is served by
 * the embedder's code, which may take its time: there the call parks, so
 * the rest of the guest runs meanwhile, and the second hazard remains.
 * On an immediate mount the call is no scheduling point, and cannot be one
 * here, under vfscore's locks: the thread gives the others their turn on
 * the way out of its system call instead (hl_hcall_yield_at_exit()).
 *
 * A rename or a link names two nodes, always of one mount: vfscore
 * answers EXDEV before it would reach here with two.
 */
static int hostfs_call_int(const struct hostfs_node *np, const char *name,
			   const struct hl_param *params, int nparams,
			   __s32 *out)
{
	if (hostfs_immediate(np)) {
		hl_hcall_yield_at_exit();
		return hl_hcall_int(name, params, nparams, out) < 0 ? -EIO : 0;
	}
	return hl_hcall_fs_int(name, params, nparams, out);
}

static int hostfs_call_vecbytes(const struct hostfs_node *np, const char *name,
				const struct hl_param *params, int nparams,
				__u8 *out, __sz cap, __sz *len)
{
	if (hostfs_immediate(np)) {
		hl_hcall_yield_at_exit();
		return hl_hcall_vecbytes(name, params, nparams, out, cap,
					 len) < 0 ? -EIO : 0;
	}
	return hl_hcall_fs_vecbytes(name, params, nparams, out, cap, len);
}

/* A successful fs_stat reply: status, size, mode, is_dir, is_file, then
 * the access, modification and status change times, each as 8 bytes of
 * seconds and 4 of nanoseconds.
 */
#define HOST_STAT_TIMES 18
#define HOST_STAT_LEN (HOST_STAT_TIMES + 3 * 12)

/*
 * Call fs_stat(np's mount, path) and decode the packed result.
 *
 * Returns 0 on success, positive errno on failure.
 * On success fills size, mode, is_dir, is_file, and @times (access,
 * modification, status change) when it is not NULL.
 */
static int host_stat(const struct hostfs_node *np, const char *path,
		     uint64_t *size,
		     uint32_t *mode, int *is_dir, int *is_file,
		     struct timespec *times)
{
	struct hl_param p[2];
	__u8 buf[HOST_STAT_LEN];
	__sz len;

	p[0].type = HL_PV_HLINT;
	p[0].i32_val = np->hf_mount_idx;
	p[1].type = HL_PV_HLSTRING;
	p[1].str.ptr = path;
	p[1].str.len = strlen(path);

	int rc = hostfs_call_vecbytes(np, "fs_stat", p, 2, buf, sizeof(buf), &len);
	if (rc < 0)
		return -rc;

	if (len < 4)
		return EIO;

	__s32 status = (__s32)(buf[0] | (buf[1] << 8) |
			       (buf[2] << 16) | (buf[3] << 24));
	if (status < 0)
		return -status;

	if (len < HOST_STAT_LEN)
		return EIO;

	if (size)
		*size = le_get(&buf[4], 8);
	if (mode)
		*mode = (uint32_t)le_get(&buf[12], 4);
	if (is_dir)
		*is_dir = buf[16];
	if (is_file)
		*is_file = buf[17];
	for (int i = 0; times && i < 3; i++) {
		const __u8 *t = &buf[HOST_STAT_TIMES + 12 * i];

		times[i].tv_sec = (time_t)le_get(t, 8);
		times[i].tv_nsec = (long)le_get(t + 8, 4);
	}

	return 0;
}

/* ── lookup ───────────────────────────────────────────────────────── */

static int
hostfs_lookup(struct vnode *dvp, const char *name, struct vnode **vpp)
{
	struct hostfs_node *dnp = dvp->v_data;
	struct hostfs_node *np;
	struct vnode *vp;
	char path[1024];
	uint64_t size = 0;
	uint32_t mode = 0;
	int is_dir = 0, is_file = 0;
	int err;

	if (hostfs_stale(dnp))
		return ESTALE;

	err = build_path(path, sizeof(path), dnp, name);
	if (err)
		return err;

	err = host_stat(dnp, path, &size, &mode,
			&is_dir, &is_file, NULL);
	if (err)
		return err;

	np = malloc(sizeof(*np));
	if (!np)
		return ENOMEM;

	strlcpy(np->hf_path, path, sizeof(np->hf_path));
	np->hf_type = is_dir ? VDIR : VREG;
	np->hf_mount_idx = dnp->hf_mount_idx;
	np->hf_mnt = dnp->hf_mnt;

	/* Allocate a vnode via the VFS layer. Use a monotonic counter
	 * as inode number since hostfs has no real inodes. */
	static uint64_t next_ino = 1;

	if (vfscore_vget(dvp->v_mount, next_ino++, &vp)) {
		/* found in cache — reuse */
		*vpp = vp;
		if (vp->v_data)
			free(np);
		else
			vp->v_data = np;
		vp->v_type = np->hf_type;
		vp->v_mode = mode;
		vp->v_size = size;
		return 0;
	}
	if (!vp) {
		free(np);
		return ENOMEM;
	}

	vp->v_data = np;
	vp->v_type = np->hf_type;
	vp->v_mode = mode;
	vp->v_size = size;
	*vpp = vp;

	return 0;
}

/* ── create ───────────────────────────────────────────────────────── */

static int
hostfs_create(struct vnode *dvp, const char *name, mode_t mode __unused)
{
	struct hostfs_node *dnp = dvp->v_data;
	char path[1024];
	int err;

	if (hostfs_stale(dnp))
		return ESTALE;

	err = build_path(path, sizeof(path), dnp, name);
	if (err)
		return err;

	/*
	 * Create by writing zero bytes at offset 0.  The host's
	 * fs_write_bytes will create the file with O_CREAT.
	 */
	struct hl_param p[5];
	__s32 ret;

	p[0].type = HL_PV_HLINT;
	p[0].i32_val = dnp->hf_mount_idx;
	p[1].type = HL_PV_HLSTRING;
	p[1].str.ptr = path;
	p[1].str.len = strlen(path);
	p[2].type = HL_PV_HLULONG;
	p[2].u64_val = 0; /* offset */
	p[3].type = HL_PV_HLINT;
	p[3].i32_val = 0; /* not append */
	p[4].type = HL_PV_HLVECBYTES;
	p[4].vec.ptr = NULL;
	p[4].vec.len = 0;

	int rc = hostfs_call_int(dnp, "fs_write_bytes", p, 5, &ret);
	if (rc < 0)
		return -rc;

	return ret < 0 ? -ret : 0;
}

/* ── read ─────────────────────────────────────────────────────────── */

static int
hostfs_read(struct vnode *vp __unused, struct vfscore_file *fp __unused,
	    struct uio *uio, int ioflag __unused)
{
	struct hostfs_node *np = vp->v_data;

	if (hostfs_stale(np))
		return ESTALE;

	HOSTFS_IO_BUFFER(buf);
	while (uio->uio_resid > 0) {
		size_t want = (size_t)uio->uio_resid;

		if (want > hostfs_io.chunk)
			want = hostfs_io.chunk;

		struct hl_param p[4];

		p[0].type = HL_PV_HLINT;
		p[0].i32_val = np->hf_mount_idx;
		p[1].type = HL_PV_HLSTRING;
		p[1].str.ptr = np->hf_path;
		p[1].str.len = strlen(np->hf_path);
		p[2].type = HL_PV_HLULONG;
		p[2].u64_val = uio->uio_offset;
		p[3].type = HL_PV_HLULONG;
		p[3].u64_val = want;

		__sz len;

		int rc = hostfs_call_vecbytes(np, "fs_read_bytes", p, 4,
					    buf, hostfs_io.result_max, &len);
		if (rc < 0)
			return -rc;

		if (len < 4)
			return EIO;

		__s32 status = (__s32)(buf[0] | (buf[1] << 8) |
				      (buf[2] << 16) | (buf[3] << 24));
		if (status < 0)
			return -status;

		size_t got = len - 4;

		if (got == 0)
			break; /* EOF */

		/* Copy data to the uio buffers. */
		size_t remaining = got;
		const __u8 *src = buf + 4;

		while (remaining > 0 && uio->uio_iovcnt > 0) {
			struct iovec *iov = uio->uio_iov;
			size_t chunk = remaining;

			if (chunk > iov->iov_len)
				chunk = iov->iov_len;

			memcpy(iov->iov_base, src, chunk);
			src += chunk;
			remaining -= chunk;

			iov->iov_base = (char *)iov->iov_base + chunk;
			iov->iov_len -= chunk;
			uio->uio_resid -= chunk;
			uio->uio_offset += chunk;

			if (iov->iov_len == 0) {
				uio->uio_iov++;
				uio->uio_iovcnt--;
			}
		}

		if (got < want)
			break; /* EOF (short read) */
	}

	return 0;
}

/* ── write ────────────────────────────────────────────────────────── */

static int
hostfs_write(struct vnode *vp, struct uio *uio, int ioflag)
{
	struct hostfs_node *np = vp->v_data;
	int append = (ioflag & IO_APPEND) ? 1 : 0;

	if (hostfs_stale(np))
		return ESTALE;

	HOSTFS_IO_BUFFER(wbuf);
	while (uio->uio_resid > 0) {
		size_t want = (size_t)uio->uio_resid;

		if (want > hostfs_io.chunk)
			want = hostfs_io.chunk;

		/* Gather from uio into wbuf. */
		size_t filled = 0;

		while (filled < want && uio->uio_iovcnt > 0) {
			struct iovec *iov = uio->uio_iov;
			size_t chunk = want - filled;

			if (chunk > iov->iov_len)
				chunk = iov->iov_len;

			memcpy(wbuf + filled, iov->iov_base, chunk);
			filled += chunk;

			iov->iov_base = (char *)iov->iov_base + chunk;
			iov->iov_len -= chunk;

			if (iov->iov_len == 0) {
				uio->uio_iov++;
				uio->uio_iovcnt--;
			}
		}

		struct hl_param p[5];
		__s32 ret;

		p[0].type = HL_PV_HLINT;
		p[0].i32_val = np->hf_mount_idx;
		p[1].type = HL_PV_HLSTRING;
		p[1].str.ptr = np->hf_path;
		p[1].str.len = strlen(np->hf_path);
		p[2].type = HL_PV_HLULONG;
		p[2].u64_val = uio->uio_offset;
		p[3].type = HL_PV_HLINT;
		p[3].i32_val = append;
		p[4].type = HL_PV_HLVECBYTES;
		p[4].vec.ptr = wbuf;
		p[4].vec.len = filled;

		int rc = hostfs_call_int(np, "fs_write_bytes", p, 5, &ret);
		if (rc < 0)
			return -rc;

		if (ret < 0)
			return -ret;

		uio->uio_resid -= filled;
		uio->uio_offset += filled;
	}

	/* Update vnode size. */
	if (uio->uio_offset > vp->v_size)
		vp->v_size = uio->uio_offset;

	return 0;
}

/* ── readdir ──────────────────────────────────────────────────────── */

/*
 * A directory is listed a page at a time. fs_list_page answers with the
 * entries whose names sort after a given name, in byte order, as many as
 * fit in one reply, and says whether more follow. An open directory keeps
 * the page it fetched last (fp->f_data), so a listing of N entries costs
 * about N / page host calls, not one call per entry.
 *
 * The next page starts after the last name of this one. The host keeps
 * nothing between calls, so a listing survives a snapshot restore, and an
 * entry that stays in the directory while it is read straight through comes
 * once, whatever is added or removed meanwhile.
 *
 * fp->f_offset counts the entries read since the start of the listing, as
 * before. It is what telldir() returns and seekdir() or lseek() set, and
 * each entry's d_off is the offset after it. An offset in the page kept is
 * served from it, and one past it is reached page by page from there. Offset
 * 0 (an open, a rewinddir()) reads the directory afresh, and an offset before
 * the page is counted out from the start again.
 *
 * The reply: status (i32), count (u32), flags (u32, bit 0: more entries
 * follow), then count entries of is_dir (u8), name length (u16) and the
 * name, as fs_list's.
 */
#define HOSTFS_LIST_HDR 12
#define HOSTFS_LIST_MORE 0x1

struct hostfs_dir {
	off_t base;		/* the offset of the page's first entry */
	__u32 count;		/* entries in the page */
	int more;		/* the host has names after the last one */
	__u32 next;		/* the entry that starts at next_pos */
	__sz next_pos;
	__sz len;		/* bytes in entries */
	char last[256];		/* the last name: the next page follows it */
	__u8 entries[];
};

/* Whether the name of @len bytes at @name sorts after @prev's @prev_len, by
 * bytes as the host sorts them.
 */
static int name_after(const char *name, __sz len, const char *prev,
		      __sz prev_len)
{
	int c = memcmp(name, prev, len < prev_len ? len : prev_len);

	return c > 0 || (c == 0 && len > prev_len);
}

/*
 * Fetch the page after @after ("" for the first) into a new hostfs_dir,
 * its first entry at offset @base. 0 or an errno.
 */
static int hostfs_dir_fetch(const struct hostfs_node *np, const char *after,
			    off_t base, struct hostfs_dir **out)
{
	struct hostfs_dir *d;
	struct hl_param p[4];
	const char *last = after;
	__u16 last_len = (__u16)strlen(after);
	__u32 count, flags, i;
	__sz len, pos;

	HOSTFS_IO_BUFFER(buf);

	p[0].type = HL_PV_HLINT;
	p[0].i32_val = np->hf_mount_idx;
	p[1].type = HL_PV_HLSTRING;
	p[1].str.ptr = np->hf_path;
	p[1].str.len = strlen(np->hf_path);
	p[2].type = HL_PV_HLSTRING;
	p[2].str.ptr = after;
	p[2].str.len = last_len;
	p[3].type = HL_PV_HLULONG;
	p[3].u64_val = hostfs_io.result_max;

	int rc = hostfs_call_vecbytes(np, "fs_list_page", p, 4, buf,
				      hostfs_io.result_max, &len);
	if (rc < 0)
		return -rc;
	if (len < 4)
		return EIO;

	__s32 status = (__s32)le_get(buf, 4);

	if (status < 0)
		return -status;
	if (len < HOSTFS_LIST_HDR)
		return EIO;
	count = (__u32)le_get(&buf[4], 4);
	flags = (__u32)le_get(&buf[8], 4);

	/* Check the whole page now, so serving it needs no checks. */
	pos = HOSTFS_LIST_HDR;
	for (i = 0; i < count; i++) {
		__u16 name_len;

		if (len - pos < 3)
			return EIO;
		name_len = (__u16)le_get(&buf[pos + 1], 2);
		pos += 3;
		if (name_len == 0 || name_len >= sizeof(d->last) ||
		    len - pos < name_len)
			return EIO;
		/* One component each, in order after the one asked for: the
		 * next page starts after the last.
		 */
		if (memchr(&buf[pos], '/', name_len) ||
		    memchr(&buf[pos], '\0', name_len) ||
		    !name_after((const char *)&buf[pos], name_len, last,
				last_len))
			return EIO;
		last = (const char *)&buf[pos];
		last_len = name_len;
		pos += name_len;
	}
	if (pos != len)
		return EIO;
	/* A host that says there is more must have moved on, or the
	 * listing would never end.
	 */
	if ((flags & HOSTFS_LIST_MORE) && count == 0)
		return EIO;

	d = malloc(sizeof(*d) + len - HOSTFS_LIST_HDR);
	if (!d)
		return ENOMEM;
	d->base = base;
	d->count = count;
	d->more = !!(flags & HOSTFS_LIST_MORE);
	d->next = 0;
	d->next_pos = 0;
	d->len = len - HOSTFS_LIST_HDR;
	memcpy(d->entries, buf + HOSTFS_LIST_HDR, d->len);
	memcpy(d->last, last, last_len);
	d->last[last_len] = '\0';
	*out = d;
	return 0;
}

/* Replace fp's page with the one after @after, at @base. */
static int hostfs_dir_refill(const struct hostfs_node *np,
			     struct vfscore_file *fp, const char *after,
			     off_t base)
{
	struct hostfs_dir *d;
	int err = hostfs_dir_fetch(np, after, base, &d);

	if (err)
		return err;
	free(fp->f_data);
	fp->f_data = d;
	return 0;
}

static int
hostfs_readdir(struct vnode *vp, struct vfscore_file *fp,
	       struct dirent64 *dir)
{
	struct hostfs_node *np = vp->v_data;
	struct hostfs_dir *d = fp->f_data;
	off_t off = fp->f_offset;
	__u32 idx;
	__sz pos;
	int err;

	if (hostfs_stale(np))
		return ESTALE;
	if (off < 0)
		return ENOENT;

	if (!d || off == 0 || off < d->base) {
		err = hostfs_dir_refill(np, fp, "", 0);
		if (err)
			return err;
		d = fp->f_data;
	}
	while (off - d->base >= (off_t)d->count) {
		if (!d->more)
			return ENOENT;
		/* d->last moves into the new page before d is freed */
		err = hostfs_dir_refill(np, fp, d->last, d->base + d->count);
		if (err)
			return err;
		d = fp->f_data;
	}

	/* Read on from the last entry served, or count from the first. */
	idx = (__u32)(off - d->base);
	if (idx < d->next) {
		d->next = 0;
		d->next_pos = 0;
	}
	pos = d->next_pos;
	for (__u32 i = d->next; i < idx; i++)
		pos += 3 + (__sz)le_get(&d->entries[pos + 1], 2);

	__u8 is_dir = d->entries[pos];
	__sz name_len = (__sz)le_get(&d->entries[pos + 1], 2);

	memcpy(dir->d_name, &d->entries[pos + 3], name_len);
	dir->d_name[name_len] = '\0';
	dir->d_type = is_dir ? DT_DIR : DT_REG;
	dir->d_fileno = off + 1;
	dir->d_off = off + 1;
	d->next = idx + 1;
	d->next_pos = pos + 3 + name_len;
	fp->f_offset = off + 1;
	return 0;
}

/* ── getattr ──────────────────────────────────────────────────────── */

static int
hostfs_getattr(struct vnode *vp, struct vattr *attr)
{
	struct hostfs_node *np = vp->v_data;
	uint64_t size = 0;
	uint32_t mode = 0;
	int is_dir = 0, is_file = 0;
	struct timespec times[3];
	int err;

	if (hostfs_stale(np))
		return ESTALE;

	err = host_stat(np, np->hf_path, &size, &mode,
			&is_dir, &is_file, times);
	if (err)
		return err;

	memset(attr, 0, sizeof(*attr));
	attr->va_type = is_dir ? VDIR : VREG;
	attr->va_mode = mode;
	attr->va_size = size;
	attr->va_nodeid = vp->v_ino;
	attr->va_atime = times[0];
	attr->va_mtime = times[1];
	attr->va_ctime = times[2];

	vp->v_size = size;
	vp->v_mode = mode;

	return 0;
}

/* ── setattr ─────────────────────────────────────────────────────── */

static int
hostfs_setattr(struct vnode *vp, struct vattr *attr)
{
	struct hostfs_node *np = vp->v_data;

	if (hostfs_stale(np))
		return ESTALE;

	if (attr->va_mask & AT_MODE) {
		struct hl_param p[3];
		__s32 ret;

		p[0].type = HL_PV_HLINT;
		p[0].i32_val = np->hf_mount_idx;
		p[1].type = HL_PV_HLSTRING;
		p[1].str.ptr = np->hf_path;
		p[1].str.len = strlen(np->hf_path);
		p[2].type = HL_PV_HLINT;
		p[2].i32_val = (int)attr->va_mode;

		int rc = hostfs_call_int(np, "fs_chmod", p, 3, &ret);
		if (rc < 0)
			return -rc;

		if (ret < 0)
			return -ret;

		vp->v_mode = attr->va_mode;
	}

	if (attr->va_mask & (AT_ATIME | AT_MTIME)) {
		struct hl_param p[7];
		__s32 ret;

		p[0].type = HL_PV_HLINT;
		p[0].i32_val = np->hf_mount_idx;
		p[1].type = HL_PV_HLSTRING;
		p[1].str.ptr = np->hf_path;
		p[1].str.len = strlen(np->hf_path);
		p[2].type = HL_PV_HLINT;
		p[2].i32_val = (attr->va_mask & AT_ATIME ? 1 : 0) |
			       (attr->va_mask & AT_MTIME ? 2 : 0);
		p[3].type = HL_PV_HLLONG;
		p[3].i64_val = attr->va_atime.tv_sec;
		p[4].type = HL_PV_HLINT;
		p[4].i32_val = (__s32)attr->va_atime.tv_nsec;
		p[5].type = HL_PV_HLLONG;
		p[5].i64_val = attr->va_mtime.tv_sec;
		p[6].type = HL_PV_HLINT;
		p[6].i32_val = (__s32)attr->va_mtime.tv_nsec;

		int rc = hostfs_call_int(np, "fs_set_times", p, 7, &ret);
		if (rc < 0)
			return -rc;

		if (ret < 0)
			return -ret;
	}

	return 0;
}

/* ── mkdir ────────────────────────────────────────────────────────── */

static int
hostfs_mkdir(struct vnode *dvp, const char *name, mode_t mode __unused)
{
	struct hostfs_node *dnp = dvp->v_data;
	char path[1024];
	int err;
	struct hl_param p[2];
	__s32 ret;

	if (hostfs_stale(dnp))
		return ESTALE;

	err = build_path(path, sizeof(path), dnp, name);
	if (err)
		return err;

	p[0].type = HL_PV_HLINT;
	p[0].i32_val = dnp->hf_mount_idx;
	p[1].type = HL_PV_HLSTRING;
	p[1].str.ptr = path;
	p[1].str.len = strlen(path);

	int rc = hostfs_call_int(dnp, "fs_mkdir", p, 2, &ret);
	if (rc < 0)
		return -rc;

	return ret < 0 ? -ret : 0;
}

/* ── remove ───────────────────────────────────────────────────────── */

static int
hostfs_remove(struct vnode *dvp __unused, struct vnode *vp,
	      const char *name __unused)
{
	struct hostfs_node *np = vp->v_data;
	struct hl_param p[2];
	__s32 ret;

	if (hostfs_stale(np))
		return ESTALE;

	p[0].type = HL_PV_HLINT;
	p[0].i32_val = np->hf_mount_idx;
	p[1].type = HL_PV_HLSTRING;
	p[1].str.ptr = np->hf_path;
	p[1].str.len = strlen(np->hf_path);

	int rc = hostfs_call_int(np, "fs_unlink", p, 2, &ret);
	if (rc < 0)
		return -rc;

	return ret < 0 ? -ret : 0;
}

/* ── rmdir ────────────────────────────────────────────────────────── */

static int
hostfs_rmdir(struct vnode *dvp, struct vnode *vp, const char *name)
{
	return hostfs_remove(dvp, vp, name);
}

/* ── rename ───────────────────────────────────────────────────────── */

static int
hostfs_rename(struct vnode *dvp, struct vnode *vp, const char *sname __unused,
	      struct vnode *tdvp, struct vnode *tvp __unused, const char *tname)
{
	struct hostfs_node *dnp = dvp->v_data;
	struct hostfs_node *np = vp->v_data;
	struct hostfs_node *tdnp = tdvp->v_data;
	char new_path[1024];
	int err;

	if (hostfs_stale(dnp))
		return ESTALE;

	err = build_path(new_path, sizeof(new_path), tdnp, tname);
	if (err)
		return err;

	struct hl_param p[3];
	__s32 ret;

	p[0].type = HL_PV_HLINT;
	p[0].i32_val = dnp->hf_mount_idx;
	p[1].type = HL_PV_HLSTRING;
	p[1].str.ptr = np->hf_path;
	p[1].str.len = strlen(np->hf_path);
	p[2].type = HL_PV_HLSTRING;
	p[2].str.ptr = new_path;
	p[2].str.len = strlen(new_path);

	int rc = hostfs_call_int(dnp, "fs_rename", p, 3, &ret);
	if (rc < 0)
		return -rc;

	if (ret < 0)
		return -ret;

	/* Update the node's path to reflect the rename. */
	strlcpy(np->hf_path, new_path, sizeof(np->hf_path));

	return 0;
}

/* ── link ─────────────────────────────────────────────────────────── */

static int
hostfs_link(struct vnode *tdvp, struct vnode *svp, const char *name)
{
	struct hostfs_node *snp = svp->v_data;
	struct hostfs_node *tdnp = tdvp->v_data;
	char dst_path[1024];
	int err;

	if (hostfs_stale(snp))
		return ESTALE;

	err = build_path(dst_path, sizeof(dst_path), tdnp, name);
	if (err)
		return err;

	struct hl_param p[3];
	__s32 ret;

	p[0].type = HL_PV_HLINT;
	p[0].i32_val = snp->hf_mount_idx;
	p[1].type = HL_PV_HLSTRING;
	p[1].str.ptr = snp->hf_path;
	p[1].str.len = strlen(snp->hf_path);
	p[2].type = HL_PV_HLSTRING;
	p[2].str.ptr = dst_path;
	p[2].str.len = strlen(dst_path);

	int rc = hostfs_call_int(snp, "fs_link", p, 3, &ret);
	if (rc < 0)
		return -rc;

	return ret < 0 ? -ret : 0;
}

/* ── symlink ──────────────────────────────────────────────────────── */

static int
hostfs_symlink(struct vnode *dvp, const char *name, const char *oldpath)
{
	struct hostfs_node *dnp = dvp->v_data;
	char link_path[1024];
	int err;

	if (hostfs_stale(dnp))
		return ESTALE;

	err = build_path(link_path, sizeof(link_path), dnp, name);
	if (err)
		return err;

	err = host_name_ok(oldpath);
	if (err)
		return err;

	struct hl_param p[3];
	__s32 ret;

	p[0].type = HL_PV_HLINT;
	p[0].i32_val = dnp->hf_mount_idx;
	p[1].type = HL_PV_HLSTRING;
	p[1].str.ptr = link_path;
	p[1].str.len = strlen(link_path);
	p[2].type = HL_PV_HLSTRING;
	p[2].str.ptr = oldpath;
	p[2].str.len = strlen(oldpath);

	int rc = hostfs_call_int(dnp, "fs_symlink", p, 3, &ret);
	if (rc < 0)
		return -rc;

	return ret < 0 ? -ret : 0;
}

/* ── readlink ─────────────────────────────────────────────────────── */

static int
hostfs_readlink(struct vnode *vp, struct uio *uio)
{
	struct hostfs_node *np = vp->v_data;
	struct hl_param p[2];
	__sz len;

	if (hostfs_stale(np))
		return ESTALE;
	HOSTFS_IO_BUFFER(buf);

	p[0].type = HL_PV_HLINT;
	p[0].i32_val = np->hf_mount_idx;
	p[1].type = HL_PV_HLSTRING;
	p[1].str.ptr = np->hf_path;
	p[1].str.len = strlen(np->hf_path);

	int rc = hostfs_call_vecbytes(np, "fs_readlink", p, 2, buf, hostfs_io.result_max,
				    &len);
	if (rc < 0)
		return -rc;

	if (len < 4)
		return EIO;

	__s32 status = (__s32)(buf[0] | (buf[1] << 8) |
			       (buf[2] << 16) | (buf[3] << 24));
	if (status < 0)
		return -status;

	size_t target_len = len - 4;
	const __u8 *target = buf + 4;

	/* Copy target path bytes into the uio. */
	size_t remaining = target_len;
	const __u8 *src = target;

	while (remaining > 0 && uio->uio_iovcnt > 0) {
		struct iovec *iov = uio->uio_iov;
		size_t chunk = remaining;

		if (chunk > iov->iov_len)
			chunk = iov->iov_len;

		memcpy(iov->iov_base, src, chunk);
		src += chunk;
		remaining -= chunk;

		iov->iov_base = (char *)iov->iov_base + chunk;
		iov->iov_len -= chunk;
		uio->uio_resid -= chunk;
		uio->uio_offset += chunk;

		if (iov->iov_len == 0) {
			uio->uio_iov++;
			uio->uio_iovcnt--;
		}
	}

	return 0;
}

/* ── truncate ─────────────────────────────────────────────────────── */

static int
hostfs_truncate(struct vnode *vp, off_t length)
{
	struct hostfs_node *np = vp->v_data;
	struct hl_param p[3];
	__s32 ret;

	if (hostfs_stale(np))
		return ESTALE;

	p[0].type = HL_PV_HLINT;
	p[0].i32_val = np->hf_mount_idx;
	p[1].type = HL_PV_HLSTRING;
	p[1].str.ptr = np->hf_path;
	p[1].str.len = strlen(np->hf_path);
	p[2].type = HL_PV_HLULONG;
	p[2].u64_val = (uint64_t)length;

	int rc = hostfs_call_int(np, "fs_truncate", p, 3, &ret);
	if (rc < 0)
		return -rc;

	if (ret == 0)
		vp->v_size = length;

	return ret < 0 ? -ret : 0;
}

/* ── inactive ─────────────────────────────────────────────────────── */

static int
hostfs_inactive(struct vnode *vp)
{
	if (vp->v_data) {
		free(vp->v_data);
		vp->v_data = NULL;
	}
	return 0;
}

/* ── close ────────────────────────────────────────────────────────── */

/* A directory's last page (see hostfs_readdir()) goes with the file. */
static int
hostfs_close(struct vnode *vp __unused, struct vfscore_file *fp)
{
	free(fp->f_data);
	fp->f_data = NULL;
	return 0;
}

/* ── Stubs ────────────────────────────────────────────────────────── */

#define hostfs_open      ((vnop_open_t)vfscore_vop_nullop)
#define hostfs_seek      ((vnop_seek_t)vfscore_vop_nullop)
#define hostfs_ioctl     ((vnop_ioctl_t)vfscore_vop_einval)
#define hostfs_fsync     ((vnop_fsync_t)vfscore_vop_nullop)
#define hostfs_cache     ((vnop_cache_t)NULL)
#define hostfs_fallocate ((vnop_fallocate_t)vfscore_vop_einval)
#define hostfs_poll      ((vnop_poll_t)vfscore_vop_einval)

struct vnops hostfs_vnops = {
	hostfs_open,
	hostfs_close,
	hostfs_read,
	hostfs_write,
	hostfs_seek,
	hostfs_ioctl,
	hostfs_fsync,
	hostfs_readdir,
	hostfs_lookup,
	hostfs_create,
	hostfs_remove,
	hostfs_rename,
	hostfs_mkdir,
	hostfs_rmdir,
	hostfs_getattr,
	hostfs_setattr,
	hostfs_inactive,
	hostfs_truncate,
	hostfs_link,
	hostfs_cache,
	hostfs_fallocate,
	hostfs_readlink,
	hostfs_symlink,
	hostfs_poll,
};
