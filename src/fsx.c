/*
 * gizlet-card: reading and writing files and directories on the data
 * filesystem through libext2fs.
 *
 * New files get their blocks in one ext2fs_fallocate() call and their data
 * in large transfers straight to those blocks: libext2fs' own file writer
 * goes one 4 KiB block at a time, which on a raw SD card is very slow.
 *
 * Copyright (C) 2026 Gizlet contributors. GPL-2.0; see LICENSE.
 */
#include "gc.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "ext2fs/ext3_extents.h"

#define FS (card.fs)
#define CHUNK_BLOCKS 1024		/* 4 MiB transfers */

static int cmp_entry(const void *a, const void *b)
{
	return strcmp(((const struct fsx_entry *) a)->name,
		      ((const struct fsx_entry *) b)->name);
}

struct list_ctx {
	struct fsx_entry *e;
	size_t n, cap;
};

static int list_cb(struct ext2_dir_entry *dirent, int offset, int blocksize,
		   char *buf, void *priv)
{
	struct list_ctx *l = priv;
	int len = ext2fs_dirent_name_len(dirent);

	(void) offset;
	(void) blocksize;
	(void) buf;
	if ((len == 1 && dirent->name[0] == '.') ||
	    (len == 2 && dirent->name[0] == '.' && dirent->name[1] == '.'))
		return 0;
	if (l->n == l->cap) {
		l->cap = l->cap ? l->cap * 2 : 32;
		l->e = realloc(l->e, l->cap * sizeof(*l->e));
		if (!l->e) {
			fputs("gizlet-card: out of memory\n", stderr);
			exit(1);
		}
	}
	l->e[l->n].name = gc_xmalloc(len + 1);
	memcpy(l->e[l->n].name, dirent->name, len);
	l->e[l->n].name[len] = 0;
	l->e[l->n].ino = dirent->inode;
	l->e[l->n].ftype = ext2fs_dirent_file_type(dirent);
	l->n++;
	return 0;
}

int fsx_list(ext2_ino_t dir, struct fsx_entry **entries, size_t *count)
{
	struct list_ctx l = { NULL, 0, 0 };
	errcode_t err;

	err = ext2fs_dir_iterate(FS, dir, 0, NULL, list_cb, &l);
	if (err) {
		fsx_free_list(l.e, l.n);
		return gc_fail_ext2(err, "reading directory %u", dir);
	}
	if (l.n)
		qsort(l.e, l.n, sizeof(*l.e), cmp_entry);
	*entries = l.e;
	*count = l.n;
	return 0;
}

void fsx_free_list(struct fsx_entry *entries, size_t count)
{
	size_t i;

	for (i = 0; i < count; i++)
		free(entries[i].name);
	free(entries);
}

int fsx_lookup(ext2_ino_t dir, const char *name, ext2_ino_t *ino)
{
	errcode_t err = ext2fs_lookup(FS, dir, name, strlen(name), NULL, ino);

	if (err == EXT2_ET_FILE_NOT_FOUND)
		return gc_fail("not_found", "%s does not exist", name);
	if (err)
		return gc_fail_ext2(err, "looking up %s", name);
	return 0;
}

int fsx_read_inode(ext2_ino_t ino, struct ext2_inode_large *inode)
{
	errcode_t err;

	memset(inode, 0, sizeof(*inode));
	err = ext2fs_read_inode_full(FS, ino, (struct ext2_inode *) inode,
				     sizeof(*inode));
	if (err)
		return gc_fail_ext2(err, "reading inode %u", ino);
	return 0;
}

int fsx_write_inode(ext2_ino_t ino, struct ext2_inode_large *inode)
{
	errcode_t err = ext2fs_write_inode_full(FS, ino, (struct ext2_inode *) inode,
						sizeof(*inode));

	if (err)
		return gc_fail_ext2(err, "writing inode %u", ino);
	return 0;
}

static int has_extra(const struct ext2_inode_large *inode, size_t field_end)
{
	return EXT2_INODE_SIZE(FS->super) > EXT2_GOOD_OLD_INODE_SIZE &&
	       EXT2_GOOD_OLD_INODE_SIZE + inode->i_extra_isize >= field_end;
}

#define EXTRA_END(f) (offsetof(struct ext2_inode_large, f) + sizeof(__u32))

static __u32 epoch_bits(long long sec)
{
	return (__u32) (((sec - (long long) (int32_t) sec) >> 32) & EXT4_EPOCH_MASK);
}

/* The kernel's encoding: low 32 bits, two epoch bits and the nanoseconds
 * in *_extra. */
static __u32 extra_ns(long long sec, long nsec)
{
	return epoch_bits(sec) | ((__u32) nsec << EXT4_EPOCH_BITS);
}

/* Access and change times now, to the nanosecond; the modification time
 * given (seconds), or now. */
static void set_times_now(struct ext2_inode_large *inode, long long mtime)
{
	long long s;
	long ns;

	gc_now(&s, &ns);
	inode->i_atime = (__u32) s;
	inode->i_ctime = (__u32) s;
	inode->i_mtime = (__u32) (mtime ? mtime : s);
	if (has_extra(inode, EXTRA_END(i_atime_extra)))
		inode->i_atime_extra = extra_ns(s, ns);
	if (has_extra(inode, EXTRA_END(i_ctime_extra)))
		inode->i_ctime_extra = extra_ns(s, ns);
	if (has_extra(inode, EXTRA_END(i_mtime_extra)))
		inode->i_mtime_extra = mtime ? epoch_bits(mtime) : extra_ns(s, ns);
}

static void set_owner(struct ext2_inode_large *inode, unsigned uid, unsigned gid)
{
	inode->i_uid = (__u16) uid;
	inode->i_gid = (__u16) gid;
	ext2fs_set_i_uid_high(*inode, (__u16) (uid >> 16));
	ext2fs_set_i_gid_high(*inode, (__u16) (gid >> 16));
}

/* The modification time as the kernel reports it: seconds and nanoseconds. */
void fsx_inode_mtime_ns(const struct ext2_inode_large *inode, long long *sec, long *nsec)
{
	*sec = fsx_inode_mtime(inode);
	*nsec = has_extra(inode, EXTRA_END(i_mtime_extra)) ?
		(long) ((inode->i_mtime_extra & EXT4_NSEC_MASK) >> EXT4_EPOCH_BITS) : 0;
}

long long fsx_inode_mtime(const struct ext2_inode_large *inode)
{
	long long sec = (int32_t) inode->i_mtime;

	if (has_extra(inode, EXTRA_END(i_mtime_extra)) &&
	    (inode->i_mtime_extra & EXT4_EPOCH_MASK))
		sec += (long long) (inode->i_mtime_extra & EXT4_EPOCH_MASK) << 32;
	return sec;
}

static void stamp(struct ext2_inode_large *inode, long long now);

/* Writes a new inode over whatever its slot held, extra space zeroed. */
static int write_new_inode(ext2_ino_t ino, struct ext2_inode_large *inode)
{
	int size = EXT2_INODE_SIZE(FS->super);
	unsigned char *buf;
	errcode_t err;
	long long now;
	long ns;

	gc_now(&now, &ns);
	if (size <= EXT2_GOOD_OLD_INODE_SIZE) {
		err = ext2fs_write_inode_full(FS, ino, (struct ext2_inode *) inode,
					      EXT2_GOOD_OLD_INODE_SIZE);
		return err ? gc_fail_ext2(err, "writing inode %u", ino) : 0;
	}
	inode->i_extra_isize = sizeof(struct ext2_inode_large) - EXT2_GOOD_OLD_INODE_SIZE;
	if (inode->i_extra_isize > size - EXT2_GOOD_OLD_INODE_SIZE)
		inode->i_extra_isize = size - EXT2_GOOD_OLD_INODE_SIZE;
	if (has_extra(inode, EXTRA_END(i_crtime))) {
		inode->i_crtime = (__u32) now;
		if (has_extra(inode, EXTRA_END(i_crtime_extra)))
			inode->i_crtime_extra = extra_ns(now, ns);
	}
	buf = calloc(1, size);
	if (!buf)
		return gc_fail("io", "out of memory");
	memcpy(buf, inode, sizeof(*inode) < (size_t) size ? sizeof(*inode) : (size_t) size);
	err = ext2fs_write_inode_full(FS, ino, (struct ext2_inode *) buf, size);
	free(buf);
	return err ? gc_fail_ext2(err, "writing inode %u", ino) : 0;
}

int fsx_walk_from(ext2_ino_t start, const char *path, ext2_ino_t *ino)
{
	char *copy = gc_strdup(path), *p = copy, *slash;
	ext2_ino_t cur = start;
	struct ext2_inode_large inode;
	int rc = 0;

	while (*p) {
		slash = strchr(p, '/');
		if (slash)
			*slash = 0;
		if (fsx_lookup(cur, p, &cur) || fsx_read_inode(cur, &inode)) {
			rc = -1;
			break;
		}
		if (slash) {
			if (LINUX_S_ISLNK(inode.i_mode)) {
				rc = gc_fail("forbidden", "%s is a symbolic link", p);
				break;
			}
			if (!LINUX_S_ISDIR(inode.i_mode)) {
				rc = gc_fail("not_found", "%s is not a directory", p);
				break;
			}
			p = slash + 1;
		} else {
			break;
		}
	}
	free(copy);
	if (!rc)
		*ino = cur;
	return rc;
}

int fsx_walk(const char *path, ext2_ino_t *ino)
{
	return fsx_walk_from(EXT2_ROOT_INO, path, ino);
}

int fsx_count_tree(ext2_ino_t dir, unsigned long long *count)
{
	struct fsx_entry *e;
	size_t n, i;
	int rc = 0;

	if (fsx_list(dir, &e, &n))
		return -1;
	*count += n;
	for (i = 0; i < n && !rc; i++) {
		struct ext2_inode_large inode;

		if (fsx_read_inode(e[i].ino, &inode))
			rc = -1;
		else if (LINUX_S_ISDIR(inode.i_mode))
			rc = fsx_count_tree(e[i].ino, count);
	}
	fsx_free_list(e, n);
	return rc;
}

/* ---- data runs ---- */

struct run {
	blk64_t lblk, pblk, len;
	int uninit;
};

static int collect_runs(ext2_ino_t ino, struct ext2_inode_large *inode,
			struct run **runs, size_t *count)
{
	struct run *r = NULL;
	size_t n = 0, cap = 0;
	errcode_t err;

	if (inode->i_flags & EXT4_EXTENTS_FL) {
		ext2_extent_handle_t h;
		struct ext2fs_extent ex;

		err = ext2fs_extent_open2(FS, ino, (struct ext2_inode *) inode, &h);
		if (err)
			return gc_fail_ext2(err, "reading the extents of inode %u", ino);
		err = ext2fs_extent_get(h, EXT2_EXTENT_ROOT, &ex);
		while (!err) {
			if ((ex.e_flags & EXT2_EXTENT_FLAGS_LEAF) && ex.e_len) {
				if (n == cap) {
					cap = cap ? cap * 2 : 16;
					r = realloc(r, cap * sizeof(*r));
					if (!r) {
						fputs("gizlet-card: out of memory\n", stderr);
						exit(1);
					}
				}
				r[n].lblk = ex.e_lblk;
				r[n].pblk = ex.e_pblk;
				r[n].len = ex.e_len;
				r[n].uninit = (ex.e_flags & EXT2_EXTENT_FLAGS_UNINIT) != 0;
				n++;
			}
			err = ext2fs_extent_get(h, EXT2_EXTENT_NEXT, &ex);
		}
		ext2fs_extent_free(h);
		if (err != EXT2_ET_EXTENT_NO_NEXT && err != EXT2_ET_NO_CURRENT_NODE) {
			free(r);
			return gc_fail_ext2(err, "reading the extents of inode %u", ino);
		}
	} else {
		blk64_t blocks = (EXT2_I_SIZE(inode) + FS->blocksize - 1) / FS->blocksize, l;

		for (l = 0; l < blocks; l++) {
			blk64_t p = 0;

			err = ext2fs_bmap2(FS, ino, (struct ext2_inode *) inode,
					   NULL, 0, l, NULL, &p);
			if (err) {
				free(r);
				return gc_fail_ext2(err, "mapping inode %u", ino);
			}
			if (!p)
				continue;
			if (n && r[n - 1].lblk + r[n - 1].len == l &&
			    r[n - 1].pblk + r[n - 1].len == p) {
				r[n - 1].len++;
				continue;
			}
			if (n == cap) {
				cap = cap ? cap * 2 : 16;
				r = realloc(r, cap * sizeof(*r));
				if (!r) {
					fputs("gizlet-card: out of memory\n", stderr);
					exit(1);
				}
			}
			r[n].lblk = l;
			r[n].pblk = p;
			r[n].len = 1;
			r[n].uninit = 0;
			n++;
		}
	}
	*runs = r;
	*count = n;
	return 0;
}

static int emit_zeros(unsigned long long n,
		      int (*cb)(void *, const void *, size_t), void *priv)
{
	static const unsigned char zeros[65536];

	while (n) {
		size_t k = n > sizeof(zeros) ? sizeof(zeros) : (size_t) n;

		if (cb(priv, zeros, k))
			return -1;
		n -= k;
	}
	return 0;
}

int fsx_read_data(ext2_ino_t ino, struct ext2_inode_large *inode,
		  int (*cb)(void *priv, const void *data, size_t len),
		  void *priv)
{
	unsigned long long size = EXT2_I_SIZE(inode), pos = 0;
	unsigned bs = FS->blocksize;
	struct run *runs = NULL;
	size_t count = 0, i;
	unsigned char *buf;
	errcode_t err;
	int rc = 0;

	if (inode->i_flags & EXT4_INLINE_DATA_FL) {
		size_t n = 0;
		void *data;

		err = ext2fs_inline_data_size(FS, ino, &n);
		if (err)
			return gc_fail_ext2(err, "reading inode %u", ino);
		data = gc_xmalloc(n + 1);
		err = ext2fs_inline_data_get(FS, ino, (struct ext2_inode *) inode, data, &n);
		if (err) {
			free(data);
			return gc_fail_ext2(err, "reading inode %u", ino);
		}
		if (n > size)
			n = (size_t) size;
		rc = cb(priv, data, n);
		free(data);
		return rc;
	}
	if (collect_runs(ino, inode, &runs, &count))
		return -1;
	buf = gc_xmalloc((size_t) CHUNK_BLOCKS * bs);
	for (i = 0; i < count && pos < size && !rc; i++) {
		unsigned long long start = runs[i].lblk * bs, off = 0;

		if (start >= size)
			break;
		if (start > pos) {
			rc = emit_zeros(start - pos, cb, priv);
			pos = start;
		}
		while (!rc && off < runs[i].len && pos < size) {
			blk64_t n = runs[i].len - off;
			size_t bytes;

			if (n > CHUNK_BLOCKS)
				n = CHUNK_BLOCKS;
			bytes = (size_t) (n * bs);
			if (pos + bytes > size)
				bytes = (size_t) (size - pos);
			if (runs[i].uninit) {
				rc = emit_zeros(bytes, cb, priv);
			} else {
				err = io_channel_read_blk64(FS->io, runs[i].pblk + off,
							    (int) n, buf);
				if (err)
					rc = gc_fail_ext2(err, "reading inode %u", ino);
				else
					rc = cb(priv, buf, bytes);
			}
			pos += bytes;
			off += n;
		}
	}
	if (!rc && pos < size)
		rc = emit_zeros(size - pos, cb, priv);
	free(buf);
	free(runs);
	return rc;
}

struct mem_reader {
	char *data;
	size_t len, max;
};

static int mem_cb(void *priv, const void *data, size_t len)
{
	struct mem_reader *m = priv;

	if (m->len + len > m->max)
		return gc_fail("invalid", "file too large");
	memcpy(m->data + m->len, data, len);
	m->len += len;
	return 0;
}

int fsx_read_small(ext2_ino_t ino, size_t max, char **data, size_t *len)
{
	struct ext2_inode_large inode;
	struct mem_reader m;

	if (fsx_read_inode(ino, &inode))
		return -1;
	if (!LINUX_S_ISREG(inode.i_mode))
		return gc_fail("invalid", "inode %u is not a regular file", ino);
	if (EXT2_I_SIZE(&inode) > max)
		return gc_fail("invalid", "inode %u is too large", ino);
	m.max = (size_t) EXT2_I_SIZE(&inode);
	m.data = gc_xmalloc(m.max + 1);
	m.len = 0;
	if (fsx_read_data(ino, &inode, mem_cb, &m)) {
		free(m.data);
		return -1;
	}
	m.data[m.len] = 0;
	*data = m.data;
	*len = m.len;
	return 0;
}

cJSON *fsx_read_json(ext2_ino_t dir, const char *name, int *present)
{
	ext2_ino_t ino;
	char *data;
	size_t len;
	cJSON *json;
	errcode_t err;

	*present = 0;
	err = ext2fs_lookup(FS, dir, name, strlen(name), NULL, &ino);
	if (err)
		return NULL;
	*present = 1;
	if (fsx_read_small(ino, 16u << 20, &data, &len)) {
		gc_clear_error();
		return NULL;
	}
	json = cJSON_ParseWithLength(data, len);
	free(data);
	return json;
}

/* ---- creating ---- */

/*
 * Zeroes the uninitialized tail of `ino`'s group inode table (from the group's
 * current first_unused inode through the end of the group's inode table) and
 * marks EXT2_BG_INODE_ZEROED before any new inode in that group is written.
 *
 * `grow` leaves newly added groups without EXT2_BG_INODE_ZEROED, so their
 * inode table blocks on a reused card still hold old bytes. Zeroing the whole
 * group's remaining table (typically 512 KiB once per 2048 inodes) is needed
 * for crash safety too: if a write is cut short after linking an inode in `g`
 * before bg_itable_unused is flushed, e2fsck -p clears bg_itable_unused for
 * the entire group and rescans all of its inode table blocks.
 */
static int zero_uninit_itable(ext2_ino_t ino)
{
	unsigned isz = EXT2_INODE_SIZE(FS->super);
	unsigned bs = FS->blocksize;
	unsigned ipg = FS->super->s_inodes_per_group;
	dgrp_t g = ext2fs_group_of_ino(FS, ino);
	unsigned unused, used, ipb, keep, chunk;
	blk64_t itable, b, end;
	unsigned char *buf;
	errcode_t err = 0;
	int touched = 0;

	if (!ext2fs_has_group_desc_csum(FS) ||
	    ext2fs_bg_flags_test(FS, g, EXT2_BG_INODE_ZEROED))
		return 0;
	unused = ext2fs_bg_itable_unused(FS, g);
	if (!unused || unused > ipg || !isz || bs % isz != 0)
		return 0;
	used = ipg - unused;
	ipb = bs / isz;
	itable = ext2fs_inode_table_loc(FS, g);
	if (!itable)
		return gc_fail_ext2(EXT2_ET_MISSING_INODE_TABLE,
				    "locating inode table for group %u", g);
	if (itable < FS->super->s_first_data_block ||
	    FS->inode_blocks_per_group == 0 ||
	    itable >= ext2fs_blocks_count(FS->super) ||
	    FS->inode_blocks_per_group >
	    ext2fs_blocks_count(FS->super) - itable)
		return gc_fail_ext2(EXT2_ET_GDESC_BAD_INODE_TABLE,
				    "locating inode table for group %u", g);
	b = itable + used / ipb;
	end = itable + FS->inode_blocks_per_group;
	chunk = CHUNK_BLOCKS;
	if (chunk > (1u << 20) / bs)
		chunk = (1u << 20) / bs;
	if (!chunk)
		chunk = 1;
	buf = calloc(chunk, bs);
	if (!buf)
		return gc_fail("io", "out of memory");
	keep = (used % ipb) * isz;
	if (keep && b < end) {
		err = io_channel_read_blk64(FS->io, b, 1, buf);
		if (!err) {
			memset(buf + keep, 0, bs - keep);
			err = io_channel_write_blk64(FS->io, b, 1, buf);
		}
		if (!err) {
			memset(buf, 0, keep);
			b++;
			touched = 1;
		}
	}
	while (!err && b < end) {
		unsigned n = (end - b < chunk) ? (unsigned) (end - b) : chunk;

		err = io_channel_write_blk64(FS->io, b, (int) n, buf);
		if (!err) {
			b += n;
			touched = 1;
		}
	}
	free(buf);
	if (touched)
		ext2fs_flush_icache(FS);
	if (err)
		return gc_fail_ext2(err, "zeroing inode table block %llu",
				    (unsigned long long) b);
	ext2fs_bg_flags_set(FS, g, EXT2_BG_INODE_ZEROED);
	ext2fs_group_desc_csum_set(FS, g);
	ext2fs_mark_super_dirty(FS);
	return 0;
}

static int alloc_inode(ext2_ino_t parent, int mode, const char *name,
		       ext2_ino_t *out)
{
	dgrp_t start_g = 0, uninit_g = 0;
	int track_uninit = 0;
	ext2_ino_t ino;
	errcode_t err;

	if (parent > 0 && parent <= FS->super->s_inodes_count)
		start_g = ext2fs_group_of_ino(FS, parent);
	if (ext2fs_has_group_desc_csum(FS) && FS->group_desc_count) {
		dgrp_t i;

		for (i = 0; i < FS->group_desc_count; i++) {
			dgrp_t g = (start_g + i) % FS->group_desc_count;

			if (ext2fs_bg_flags_test(FS, g, EXT2_BG_INODE_UNINIT)) {
				if (ext2fs_bg_flags_test(FS, g, EXT2_BG_BLOCK_UNINIT)) {
					uninit_g = g;
					track_uninit = 1;
				}
				break;
			}
			if (ext2fs_bg_free_inodes_count(FS, g) > 0)
				break;
		}
	}
	err = ext2fs_new_inode(FS, parent, mode, NULL, &ino);
	/* libext2fs's check_inode_uninit clears EXT2_BG_BLOCK_UNINIT without
	 * marking the block bitmap dirty; mark it so flush writes the bitmap. */
	if (track_uninit && !ext2fs_bg_flags_test(FS, uninit_g, EXT2_BG_BLOCK_UNINIT))
		ext2fs_mark_bb_dirty(FS);
	if (err)
		return gc_fail_ext2(err, "allocating an inode for %s", name);
	if (zero_uninit_itable(ino))
		return -1;
	*out = ino;
	return 0;
}

/*
 * Creates a directory in an order that leaves, wherever it is cut short,
 * a filesystem e2fsck -p repairs without asking:
 *   1. the inode, complete but deleted (no links, dtime set), which
 *      e2fsck treats as unused;
 *   2. the directory block, which nothing refers to yet;
 *   3. the entry in the parent, naming an inode that is still unused, so
 *      e2fsck clears the entry; its file type matches the inode's mode,
 *      which e2fsck compares when the slot lies in the group's unused
 *      inode area on the card;
 *   4. the inode with its links;
 *   5. the parent's link count, which e2fsck -p corrects if it is off.
 * ext2fs_mkdir2 writes the inode with the extent flag before its extent
 * header and before the entry exists, either of which e2fsck -p refuses.
 */
static int mkdir_owned(ext2_ino_t parent, const char *name, int mode, unsigned uid,
		       unsigned gid, long long mtime, ext2_ino_t *ret, blk64_t prefer)
{
	struct ext2_inode_large inode, pinode;
	long long now = 0;
	ext2_ino_t ino, existing;
	blk64_t blk = 0;
	char *block = NULL;
	errcode_t err;

	if (!ext2fs_lookup(FS, parent, name, strlen(name), NULL, &existing))
		return gc_fail("exists", "%s already exists", name);
	if (alloc_inode(parent, LINUX_S_IFDIR | 0755, name, &ino))
		return -1;
	memset(&inode, 0, sizeof(inode));
	err = ext2fs_new_block2(FS, ext2fs_find_inode_goal(FS, ino, (struct ext2_inode *) &inode, 0),
				NULL, &blk);
	if (err)
		return gc_fail_ext2(err, "allocating a block for %s", name);
	/* Keep i_generation at 0 (matching create_file and ext2fs_mkdir2):
	 * write_new_inode writes the slot before ext2fs_write_dir_block4 hashes
	 * it, and a freshly grown group's slot may hold arbitrary old bytes. */
	inode.i_mode = LINUX_S_IFDIR | (mode & 07777);
	set_owner(&inode, uid, gid);
	inode.i_size = FS->blocksize;
	ext2fs_iblk_set(FS, (struct ext2_inode *) &inode, 1);
	if (ext2fs_has_feature_extents(FS->super)) {
		struct ext3_extent_header *eh = (struct ext3_extent_header *) inode.i_block;
		struct ext3_extent *ex = (struct ext3_extent *) (eh + 1);

		eh->eh_magic = ext2fs_cpu_to_le16(EXT3_EXT_MAGIC);
		eh->eh_entries = ext2fs_cpu_to_le16(1);
		eh->eh_max = ext2fs_cpu_to_le16((sizeof(inode.i_block) - sizeof(*eh)) / sizeof(*ex));
		eh->eh_depth = 0;
		ex->ee_block = 0;
		ex->ee_len = ext2fs_cpu_to_le16(1);
		ex->ee_start = ext2fs_cpu_to_le32((__u32) blk);
		ex->ee_start_hi = ext2fs_cpu_to_le16((__u16) (blk >> 32));
		inode.i_flags |= EXT4_EXTENTS_FL;
	} else {
		inode.i_block[0] = (__u32) blk;
	}
	set_times_now(&inode, mtime);
	inode.i_links_count = 0;
	ext2fs_set_dtime(FS, (struct ext2_inode *) &inode);
	/* Write the inode before lowering bg_itable_unused via alloc stats, so
	 * a write failure never exposes an unwritten slot to e2fsck. */
	if (write_new_inode(ino, &inode))
		return -1;
	ext2fs_inode_alloc_stats2(FS, ino, +1, 1);
	ext2fs_block_alloc_stats2(FS, blk, +1);
	err = ext2fs_new_dir_block(FS, ino, parent, &block);
	if (!err)
		err = ext2fs_write_dir_block4(FS, blk, block, 0, ino);
	ext2fs_free_mem(&block);
	if (err) {
		gc_fail_ext2(err, "creating directory %s", name);
		goto undo;
	}
	if (fsx_link(parent, name, ino, EXT2_FT_DIR, prefer))
		goto undo;
	inode.i_links_count = 2;
	inode.i_dtime = 0;
	if (fsx_write_inode(ino, &inode))
		return -1;
	if (fsx_read_inode(parent, &pinode))
		return -1;
	if (pinode.i_links_count >= EXT2_LINK_MAX - 1 || pinode.i_links_count <= 1)
		pinode.i_links_count = 1;	/* dir_nlink: too many to count */
	else
		pinode.i_links_count++;
	stamp(&pinode, now);
	if (fsx_write_inode(parent, &pinode))
		return -1;
	*ret = ino;
	return 0;
undo:
	ext2fs_block_alloc_stats2(FS, blk, -1);
	ext2fs_inode_alloc_stats2(FS, ino, -1, 1);
	return -1;
}

int fsx_mkdir(ext2_ino_t parent, const char *name, int mode, long long mtime,
	      ext2_ino_t *ret)
{
	return mkdir_owned(parent, name, mode, 0, 0, mtime, ret, 0);
}

int fsx_mkdir_owned(ext2_ino_t parent, const char *name, int mode, unsigned uid,
		    unsigned gid, long long mtime, ext2_ino_t *ret)
{
	return mkdir_owned(parent, name, mode, uid, gid, mtime, ret, 0);
}

/* fsx_mkdir, its entry in the parent's block `prefer` when it has room. */
int fsx_mkdir_at(ext2_ino_t parent, const char *name, int mode, long long mtime,
		 ext2_ino_t *ret, blk64_t prefer)
{
	return mkdir_owned(parent, name, mode, 0, 0, mtime, ret, prefer);
}

unsigned long long fsx_blocks_for(unsigned long long bytes)
{
	unsigned bs = FS->blocksize;
	unsigned long long blocks = (bytes + bs - 1) / bs;

	/* Extent tree leaves: one per 340 extents, extents of up to 32768
	 * blocks, assuming free space in runs of at least 256 blocks. */
	if (blocks > 4)
		blocks += blocks / (340ULL * 256) + 1;
	return blocks;
}

typedef long long (*source_fn)(void *priv, void *buf, size_t len);

struct create_args {
	ext2_ino_t parent;
	const char *name;
	int mode;
	unsigned uid, gid;
	unsigned long long size;
	long long mtime;
	source_fn read;
	void *priv;
	unsigned char *sha;
	uint64_t *done;
	uint64_t total;
	const char *label;
	blk64_t prefer;			/* the directory block for its entry */
	ext2_ino_t *out_ino;
};

static int create_file(struct create_args *a)
{
	struct ext2_inode_large inode;
	unsigned bs = FS->blocksize;
	unsigned long long nblocks = (a->size + bs - 1) / bs, written = 0;
	struct run *runs = NULL;
	size_t count = 0, i;
	unsigned char *buf = NULL;
	struct sha256 sha;
	ext2_ino_t ino;
	errcode_t err;
	int linked = 0;

	sha256_init(&sha);
	if (alloc_inode(a->parent, LINUX_S_IFREG | a->mode, a->name, &ino))
		return -1;
	memset(&inode, 0, sizeof(inode));
	inode.i_mode = LINUX_S_IFREG | (a->mode & 07777);
	set_owner(&inode, a->uid, a->gid);
	inode.i_links_count = 1;
	inode.i_extra_isize = sizeof(struct ext2_inode_large) - EXT2_GOOD_OLD_INODE_SIZE;
	set_times_now(&inode, a->mtime);
	err = ext2fs_inode_size_set(FS, (struct ext2_inode *) &inode, a->size);
	if (err)
		return gc_fail_ext2(err, "setting the size of %s", a->name);
	if (ext2fs_has_feature_extents(FS->super)) {
		ext2_extent_handle_t h;

		err = ext2fs_extent_open2(FS, ino, (struct ext2_inode *) &inode, &h);
		if (err)
			return gc_fail_ext2(err, "creating %s", a->name);
		ext2fs_extent_free(h);
	}
	if (write_new_inode(ino, &inode))
		return -1;
	ext2fs_inode_alloc_stats2(FS, ino, +1, 0);
	if (fsx_link(a->parent, a->name, ino, EXT2_FT_REG_FILE, a->prefer)) {
		struct gc_error saved = gc_err;

		inode.i_links_count = 0;
		ext2fs_set_dtime(FS, (struct ext2_inode *) &inode);
		ext2fs_write_inode_full(FS, ino, (struct ext2_inode *) &inode, sizeof(inode));
		ext2fs_inode_alloc_stats2(FS, ino, -1, 0);
		gc_err = saved;
		return -1;
	}
	linked = 1;
	if (nblocks) {
		err = ext2fs_fallocate(FS, EXT2_FALLOCATE_FORCE_INIT, ino,
				       (struct ext2_inode *) &inode, ~0ULL, 0, nblocks);
		if (err) {
			gc_fail_ext2(err, "allocating %llu blocks for %s", nblocks, a->name);
			goto fail;
		}
		if (fsx_write_inode(ino, &inode))
			goto fail;
		if (collect_runs(ino, &inode, &runs, &count))
			goto fail;
		buf = gc_xmalloc((size_t) CHUNK_BLOCKS * bs);
	}
	for (i = 0; i < count; i++) {
		blk64_t off = 0;

		while (off < runs[i].len && written < a->size) {
			blk64_t n = runs[i].len - off;
			size_t want;
			long long got;

			if (gc_check_stop())
				goto fail;
			if (n > CHUNK_BLOCKS)
				n = CHUNK_BLOCKS;
			want = (size_t) (n * bs);
			if (written + want > a->size)
				want = (size_t) (a->size - written);
			got = a->read(a->priv, buf, want);
			if (got < 0)
				goto fail;
			if ((size_t) got != want) {
				gc_fail("checksum", "%s changed while it was copied", a->label);
				goto fail;
			}
			sha256_update(&sha, buf, want);
			if (want % bs)
				memset(buf + want, 0, bs - want % bs);
			err = io_channel_write_blk64(FS->io, runs[i].pblk + off,
						     (int) ((want + bs - 1) / bs), buf);
			if (err) {
				gc_fail_ext2(err, "writing %s", a->name);
				goto fail;
			}
			written += want;
			off += n;
			if (a->done) {
				*a->done += want;
				gc_progress(*a->done, a->total, a->label);
			}
		}
	}
	if (written != a->size) {
		gc_fail("io", "%s: extents do not cover the file", a->name);
		goto fail;
	}
	if (a->read) {
		unsigned char extra;

		if (a->read(a->priv, &extra, 1) != 0) {
			gc_fail("checksum", "%s changed while it was copied", a->label);
			goto fail;
		}
	}
	free(buf);
	free(runs);
	if (a->sha)
		sha256_final(&sha, a->sha);
	if (a->out_ino)
		*a->out_ino = ino;
	return 0;
fail:
	free(buf);
	free(runs);
	if (linked) {
		struct gc_error saved = gc_err;

		gc_clear_error();
		fsx_remove(a->parent, a->name);
		gc_err = saved;
	}
	return -1;
}

static long long host_source(void *priv, void *buf, size_t len)
{
	struct host_file *f = priv;
	size_t got = 0;

	while (got < len) {
		long long n = host_read(f, (char *) buf + got, len - got);

		if (n < 0)
			return -1;
		if (n == 0)
			break;
		got += (size_t) n;
	}
	return (long long) got;
}

int fsx_write_from_host(ext2_ino_t parent, const char *name, int mode,
			unsigned uid, unsigned gid,
			const char *src, unsigned long long size,
			long long mtime, unsigned char sha[32],
			uint64_t *done, uint64_t total, const char *label)
{
	struct create_args a;
	struct host_file *f = host_open_read(src);
	int rc;

	if (!f)
		return host_fail("opening", src);
	memset(&a, 0, sizeof(a));
	a.parent = parent;
	a.name = name;
	a.mode = mode;
	a.uid = uid;
	a.gid = gid;
	a.size = size;
	a.mtime = mtime;
	a.read = host_source;
	a.priv = f;
	a.sha = sha;
	a.done = done;
	a.total = total;
	a.label = label;
	rc = create_file(&a);
	host_close(f);
	return rc;
}

struct mem_source {
	const unsigned char *data;
	size_t len, pos;
};

static long long mem_source(void *priv, void *buf, size_t len)
{
	struct mem_source *m = priv;
	size_t n = m->len - m->pos < len ? m->len - m->pos : len;

	memcpy(buf, m->data + m->pos, n);
	m->pos += n;
	return (long long) n;
}

int fsx_write_buffer(ext2_ino_t parent, const char *name, int mode,
		     const void *data, size_t len)
{
	struct create_args a;
	struct mem_source m = { data, len, 0 };

	memset(&a, 0, sizeof(a));
	a.parent = parent;
	a.name = name;
	a.mode = mode;
	a.size = len;
	a.read = mem_source;
	a.priv = &m;
	a.label = name;
	return create_file(&a);
}

/* ---- hashing ---- */

struct hash_ctx {
	struct sha256 sha;
	unsigned long long size;
	uint64_t *done;
	uint64_t total;
	const char *label;
};

static int hash_cb(void *priv, const void *data, size_t len)
{
	struct hash_ctx *h = priv;

	if (gc_check_stop())
		return -1;
	sha256_update(&h->sha, data, len);
	h->size += len;
	if (h->done) {
		*h->done += len;
		gc_progress(*h->done, h->total, h->label);
	}
	return 0;
}

int fsx_hash(ext2_ino_t ino, unsigned char sha[32], unsigned long long *size,
	     uint64_t *done, uint64_t total, const char *label)
{
	struct ext2_inode_large inode;
	struct hash_ctx h;

	if (fsx_read_inode(ino, &inode))
		return -1;
	if (!LINUX_S_ISREG(inode.i_mode))
		return gc_fail("invalid", "%s is not a regular file", label);
	sha256_init(&h.sha);
	h.size = 0;
	h.done = done;
	h.total = total;
	h.label = label;
	if (fsx_read_data(ino, &inode, hash_cb, &h))
		return -1;
	sha256_final(&h.sha, sha);
	if (size)
		*size = h.size;
	return 0;
}

/* ---- removing and renaming ---- */

static int release_inode(ext2_ino_t ino, struct ext2_inode_large *inode)
{
	int is_dir = LINUX_S_ISDIR(inode->i_mode);
	errcode_t err;

	if (!is_dir && inode->i_links_count > 1) {
		inode->i_links_count--;
		return fsx_write_inode(ino, inode);
	}
	inode->i_links_count = 0;
	ext2fs_set_dtime(FS, (struct ext2_inode *) inode);
	err = ext2fs_free_ext_attr(FS, ino, inode);
	if (err)
		return gc_fail_ext2(err, "freeing the attributes of inode %u", ino);
	if (ext2fs_inode_has_valid_blocks2(FS, (struct ext2_inode *) inode)) {
		err = ext2fs_punch(FS, ino, (struct ext2_inode *) inode, NULL, 0, ~0ULL);
		if (err)
			return gc_fail_ext2(err, "freeing the blocks of inode %u", ino);
	}
	ext2fs_inode_alloc_stats2(FS, ino, -1, is_dir);
	return fsx_write_inode(ino, inode);
}

/*
 * Releases everything below a directory that is about to go. The entries
 * stay in the directory's blocks until it is freed itself: cut short, the
 * handheld's e2fsck -p clears entries for unused inodes, while inodes
 * unlinked first would be left unattached.
 */
static int remove_contents(ext2_ino_t dir, int depth)
{
	struct fsx_entry *e;
	size_t n, i;
	int rc = 0;

	if (depth > 4096)
		return gc_fail("invalid", "directories nested too deeply");
	if (fsx_list(dir, &e, &n))
		return -1;
	for (i = 0; i < n && !rc; i++) {
		struct ext2_inode_large inode;

		if (fsx_read_inode(e[i].ino, &inode)) {
			rc = -1;
			break;
		}
		if (LINUX_S_ISDIR(inode.i_mode)) {
			if (remove_contents(e[i].ino, depth + 1) ||
			    fsx_read_inode(e[i].ino, &inode)) {
				rc = -1;
				break;
			}
		}
		rc = release_inode(e[i].ino, &inode);
	}
	fsx_free_list(e, n);
	return rc;
}

/* Modification and change times now (the argument is ignored: gc_now
 * gives nanoseconds). */
static void stamp(struct ext2_inode_large *inode, long long now)
{
	long ns;

	gc_now(&now, &ns);
	inode->i_mtime = (__u32) now;
	inode->i_ctime = (__u32) now;
	if (has_extra(inode, EXTRA_END(i_mtime_extra)))
		inode->i_mtime_extra = extra_ns(now, ns);
	if (has_extra(inode, EXTRA_END(i_ctime_extra)))
		inode->i_ctime_extra = extra_ns(now, ns);
}

int fsx_touch(ext2_ino_t dir)
{
	struct ext2_inode_large inode;

	if (fsx_read_inode(dir, &inode))
		return -1;
	stamp(&inode, (long long) time(NULL));
	return fsx_write_inode(dir, &inode);
}

/* A subdirectory went away: one link less, unless dir_nlink stopped
 * counting (1). Also stamps the directory's times. */
static int drop_subdir_link(ext2_ino_t dir, int is_dir)
{
	struct ext2_inode_large inode;

	if (fsx_read_inode(dir, &inode))
		return -1;
	if (is_dir && inode.i_links_count > 2)
		inode.i_links_count--;
	stamp(&inode, (long long) time(NULL));
	return fsx_write_inode(dir, &inode);
}

/*
 * Removing and renaming keep every intermediate state one that e2fsck -p
 * (which the handheld runs on a card whose write was cut short) repairs
 * without asking: an inode is released before the entry naming it goes
 * (e2fsck clears entries for unused inodes), never left allocated without
 * a name (an unattached inode with blocks, or a directory, needs a
 * manual e2fsck), and a directory never has two names.
 */
int fsx_remove(ext2_ino_t dir, const char *name)
{
	struct ext2_inode_large inode;
	ext2_ino_t ino;
	errcode_t err;
	int is_dir;

	if (fsx_lookup(dir, name, &ino) || fsx_read_inode(ino, &inode))
		return -1;
	is_dir = LINUX_S_ISDIR(inode.i_mode);
	if (is_dir && (remove_contents(ino, 0) || fsx_read_inode(ino, &inode)))
		return -1;
	if (release_inode(ino, &inode))
		return -1;
	err = ext2fs_unlink(FS, dir, name, ino, 0);
	if (err)
		return gc_fail_ext2(err, "unlinking %s", name);
	return drop_subdir_link(dir, is_dir);
}

static int mode_ftype(unsigned mode)
{
	if (LINUX_S_ISREG(mode))
		return EXT2_FT_REG_FILE;
	if (LINUX_S_ISDIR(mode))
		return EXT2_FT_DIR;
	if (LINUX_S_ISLNK(mode))
		return EXT2_FT_SYMLINK;
	if (LINUX_S_ISCHR(mode))
		return EXT2_FT_CHRDEV;
	if (LINUX_S_ISBLK(mode))
		return EXT2_FT_BLKDEV;
	if (LINUX_S_ISFIFO(mode))
		return EXT2_FT_FIFO;
	if (LINUX_S_ISSOCK(mode))
		return EXT2_FT_SOCK;
	return EXT2_FT_UNKNOWN;
}


/* `from` gets the name `to`, which is free: in one block write, as a
 * directory must be renamed; a file whose new name does not fit its block
 * gets two names for a moment, which e2fsck -p corrects. */
static int rename_entry(ext2_ino_t dir, const char *from, const char *to,
			ext2_ino_t ino, int ftype)
{
	errcode_t err;
	int indexed;

	if (dirblk_indexed(dir, &indexed))
		return -1;
	if (indexed && ftype == EXT2_FT_DIR) {
		if (dirblk_unindex(dir))
			return -1;
		indexed = 0;
	}
	if (!indexed) {
		if (!dirblk_rename(dir, from, to))
			return fsx_touch(dir);
		if (ftype == EXT2_FT_DIR || strcmp(gc_err.code, "unsupported"))
			return -1;
		gc_clear_error();
	}
	err = ext2fs_link(FS, dir, to, ino, ftype | EXT2FS_LINK_EXPAND);
	if (err)
		return gc_fail_ext2(err, "linking %s", to);
	err = ext2fs_unlink(FS, dir, from, ino, 0);
	if (err)
		return gc_fail_ext2(err, "unlinking %s", from);
	return fsx_touch(dir);
}

int fsx_rename(ext2_ino_t dir, const char *from, const char *to)
{
	struct ext2_inode_large src;
	ext2_ino_t ino, old_ino;
	errcode_t err;

	if (fsx_lookup(dir, from, &ino) || fsx_read_inode(ino, &src))
		return -1;
	err = ext2fs_lookup(FS, dir, to, strlen(to), NULL, &old_ino);
	if (!err) {
		if (old_ino == ino)
			return 0;
		/* What `to` named goes first. */
		if (fsx_remove(dir, to))
			return -1;
	} else if (err != EXT2_ET_FILE_NOT_FOUND) {
		return gc_fail_ext2(err, "looking up %s", to);
	}
	return rename_entry(dir, from, to, ino, mode_ftype(src.i_mode));
}

/* ---- placing entries, atomic writes ---- */

/* Links `name` in dir, in the block `prefer` when it has room (a linear
 * directory), else where libext2fs puts it. */
int fsx_link(ext2_ino_t dir, const char *name, ext2_ino_t ino, int ftype, blk64_t prefer)
{
	errcode_t err;
	int indexed, rc;

	if (prefer) {
		if (dirblk_indexed(dir, &indexed))
			return -1;
		if (!indexed) {
			rc = dirblk_insert(dir, prefer, name, ino, ftype);
			if (rc <= 0)
				return rc;
		}
	}
	err = ext2fs_link(FS, dir, name, ino, ftype | EXT2FS_LINK_EXPAND);
	return err ? gc_fail_ext2(err, "linking %s", name) : 0;
}

int fsx_hardlink(ext2_ino_t dir, const char *name, ext2_ino_t ino, blk64_t prefer)
{
	struct ext2_inode_large inode;
	ext2_ino_t existing;
	long long now;
	long ns;

	if (!ext2fs_lookup(FS, dir, name, strlen(name), NULL, &existing))
		return gc_fail("exists", "%s already exists", name);
	if (fsx_read_inode(ino, &inode))
		return -1;
	if (!LINUX_S_ISREG(inode.i_mode))
		return gc_fail("invalid", "inode %u is not a regular file", ino);
	if (inode.i_links_count < 1 || inode.i_links_count >= EXT2_LINK_MAX)
		return gc_fail("reuse_invalid", "inode %u link count %u cannot be incremented",
			       ino, (unsigned) inode.i_links_count);
	/* Write the incremented link count before adding the directory entry:
	 * if cut short before linking, e2fsck -p fixes the ref count cleanly. */
	inode.i_links_count++;
	gc_now(&now, &ns);
	inode.i_ctime = (__u32) now;
	if (has_extra(&inode, EXTRA_END(i_ctime_extra)))
		inode.i_ctime_extra = extra_ns(now, ns);
	if (fsx_write_inode(ino, &inode))
		return -1;
	if (fsx_link(dir, name, ino, EXT2_FT_REG_FILE, prefer)) {
		struct gc_error saved = gc_err;

		gc_clear_error();
		inode.i_links_count--;
		fsx_write_inode(ino, &inode);
		gc_err = saved;
		return -1;
	}
	return 0;
}

int fsx_create(ext2_ino_t parent, const char *name, int mode,
	       unsigned long long size, long long (*read)(void *, void *, size_t),
	       void *priv, unsigned char sha[32], uint64_t *done, uint64_t total,
	       const char *label, blk64_t prefer, ext2_ino_t *ino)
{
	struct create_args a;

	memset(&a, 0, sizeof(a));
	a.parent = parent;
	a.name = name;
	a.mode = mode;
	a.size = size;
	a.read = read;
	a.priv = priv;
	a.sha = sha;
	a.done = done;
	a.total = total;
	a.label = label ? label : name;
	a.prefer = prefer;
	a.out_ino = ino;
	return create_file(&a);
}

int fsx_set_mode(ext2_ino_t ino, int mode)
{
	struct ext2_inode_large inode;

	if (fsx_read_inode(ino, &inode))
		return -1;
	inode.i_mode = (inode.i_mode & ~07777) | (mode & 07777);
	stamp(&inode, 0);
	inode.i_mtime = inode.i_mtime;		/* chmod changes ctime only */
	return fsx_write_inode(ino, &inode);
}

/* Rust's Path::with_extension(format!("{n}.tmp")) on a file name. */
static char *tmp_name(const char *name)
{
	const char *dot = strrchr(name, '.');
	size_t stem = dot && dot != name ? (size_t) (dot - name) : strlen(name);
	size_t len = stem + 32;
	char *out = gc_xmalloc(len);
	unsigned long pid;

#ifdef _WIN32
	pid = (unsigned long) GetCurrentProcessId();
#else
	pid = (unsigned long) getpid();
#endif
	snprintf(out, len, "%.*s.%lu.tmp", (int) stem, name, pid);
	return out;
}

/*
 * The launcher's write_atomic: the bytes into `<stem>.<pid>.tmp`, then that
 * renamed over `name`. The temporary file is put in the block that holds
 * `name`, so the replacement is one block write that exchanges the two
 * entries' inodes; the temporary name, holding the old file, then goes.
 */
int fsx_write_atomic_mode(ext2_ino_t dir, const char *name, int mode,
			  const void *data, size_t len)
{
	struct mem_source m = { data, len, 0 };
	struct ext2_inode_large inode;
	char *tmp = tmp_name(name);
	ext2_ino_t old, ino;
	blk64_t blk = 0;
	unsigned room;
	int indexed, have_old, rc = -1;

	if (dirblk_indexed(dir, &indexed) || (indexed && dirblk_unindex(dir)))
		goto out;
	if (!ext2fs_lookup(FS, dir, tmp, strlen(tmp), NULL, &old) && fsx_remove(dir, tmp))
		goto out;
	have_old = !ext2fs_lookup(FS, dir, name, strlen(name), NULL, &old);
	if (have_old) {
		if (fsx_read_inode(old, &inode))
			goto out;
		if (LINUX_S_ISDIR(inode.i_mode)) {
			gc_fail("invalid", "%s is a directory", name);
			goto out;
		}
		if (dirblk_find(dir, name, &blk, &room))
			goto out;
		if (room < dirblk_need(strlen(tmp)))
			blk = 0;
	}
	if (fsx_create(dir, tmp, mode, len, mem_source, &m, NULL, NULL, 0, name, blk, &ino))
		goto out;
	if (!have_old) {
		rc = dirblk_rename(dir, tmp, name) || fsx_touch(dir) ? -1 : 0;
		goto out;
	}
	rc = dirblk_swap(dir, tmp, name);
	if (rc == 1) {
		/* Not in one block: no replacement e2fsck -p would finish.
		 * The temporary file goes; callers check for room first. */
		gc_fail("unsupported", "no room beside %s in its directory block", name);
		rc = -1;
	}
	if (rc == 0)
		rc = fsx_remove(dir, tmp) || fsx_touch(dir) ? -1 : 0;
	else {
		struct gc_error saved = gc_err;

		gc_clear_error();
		fsx_remove(dir, tmp);
		gc_err = saved;
	}
out:
	free(tmp);
	return rc;
}

int fsx_write_atomic(ext2_ino_t dir, const char *name, const void *data, size_t len)
{
	return fsx_write_atomic_mode(dir, name, 0600, data, len);
}

/* Sets the modification time; where the inode has no room for
 * nanoseconds they are dropped. Returns what is stored. */
int fsx_set_mtime_ns(ext2_ino_t ino, long long *sec, long *nsec)
{
	struct ext2_inode_large inode;

	if (fsx_read_inode(ino, &inode))
		return -1;
	inode.i_mtime = (__u32) *sec;
	if (has_extra(&inode, EXTRA_END(i_mtime_extra)))
		inode.i_mtime_extra = extra_ns(*sec, *nsec);
	else
		*nsec = 0;
	return fsx_write_inode(ino, &inode);
}

/* ---- random access to a file on the card ---- */

struct fsx_reader {
	struct ext2_inode_large inode;
	struct run *runs;
	size_t count;
	unsigned long long size;
	unsigned char *block;
};

int fsx_reader_open(ext2_ino_t ino, struct fsx_reader **out)
{
	struct fsx_reader *r = calloc(1, sizeof(*r));

	if (!r) {
		fputs("gizlet-card: out of memory\n", stderr);
		exit(1);
	}
	if (fsx_read_inode(ino, &r->inode)) {
		free(r);
		return -1;
	}
	if (!LINUX_S_ISREG(r->inode.i_mode) || (r->inode.i_flags & EXT4_INLINE_DATA_FL)) {
		free(r);
		return gc_fail("invalid", "inode %u is not a regular file", ino);
	}
	if (collect_runs(ino, &r->inode, &r->runs, &r->count)) {
		free(r);
		return -1;
	}
	r->size = EXT2_I_SIZE(&r->inode);
	r->block = gc_xmalloc(FS->blocksize);
	*out = r;
	return 0;
}

unsigned long long fsx_reader_size(struct fsx_reader *r)
{
	return r->size;
}

void fsx_reader_close(struct fsx_reader *r)
{
	if (!r)
		return;
	free(r->runs);
	free(r->block);
	free(r);
}

int fsx_reader_pread(void *priv, unsigned long long off, void *buf, size_t len, size_t *got)
{
	struct fsx_reader *r = priv;
	unsigned bs = FS->blocksize;
	unsigned char *out = buf;
	size_t done = 0;

	if (off >= r->size)
		len = 0;
	else if (len > r->size - off)
		len = (size_t) (r->size - off);
	while (done < len) {
		blk64_t lblk = (off + done) / bs;
		size_t boff = (size_t) ((off + done) % bs), lo = 0, hi = r->count, n;
		const struct run *run = NULL;
		errcode_t err;

		while (lo < hi) {
			size_t mid = (lo + hi) / 2;

			if (r->runs[mid].lblk + r->runs[mid].len <= lblk)
				lo = mid + 1;
			else
				hi = mid;
		}
		if (lo < r->count && r->runs[lo].lblk <= lblk)
			run = &r->runs[lo];
		if (!run || run->uninit) {
			n = bs - boff < len - done ? bs - boff : len - done;
			memset(out + done, 0, n);
			done += n;
			continue;
		}
		if (!boff && len - done >= bs) {
			blk64_t contig = run->lblk + run->len - lblk, blocks = (len - done) / bs;

			if (blocks > contig)
				blocks = contig;
			if (blocks > CHUNK_BLOCKS)
				blocks = CHUNK_BLOCKS;
			err = io_channel_read_blk64(FS->io, run->pblk + (lblk - run->lblk),
						    (int) blocks, out + done);
			if (err)
				return gc_fail_ext2(err, "reading a file on the card");
			done += (size_t) (blocks * bs);
			continue;
		}
		err = io_channel_read_blk64(FS->io, run->pblk + (lblk - run->lblk), 1, r->block);
		if (err)
			return gc_fail_ext2(err, "reading a file on the card");
		n = bs - boff < len - done ? bs - boff : len - done;
		memcpy(out + done, r->block + boff, n);
		done += n;
	}
	*got = done;
	return 0;
}
