/*
 * gizlet-card: changes to one directory block at a time.
 *
 * The handheld's installer renames folders (`<id>` to `.old-<id>`, the
 * staging folder to `<id>`) and files (`origins.<n>.tmp` over
 * `origins.json`) with rename(2), which the kernel journals. gizlet-card
 * writes without the journal, so a rename must be one block write: a
 * directory with two names, or with none, is something e2fsck -p (which
 * the handheld runs on a card whose write was cut short) does not repair.
 * These functions rewrite one block of a linear directory: a name in
 * place, or the block repacked when the new name is longer, or two
 * entries' inodes exchanged. An indexed (htree) directory is first made
 * linear (its root block rewritten as a plain one, then its index flag
 * cleared), each step one that e2fsck -p repairs if it is the last.
 *
 * Copyright (C) 2026 Gizlet contributors. GPL-2.0; see LICENSE.
 */
#include "gc.h"

#include <stdlib.h>
#include <string.h>

#define FS (card.fs)

struct dent {
	unsigned off, rec_len, name_len;
	ext2_ino_t ino;
	int ftype;
	char name[256];
};

unsigned dirblk_need(size_t name_len)
{
	return (unsigned) ((name_len + 8 + 3) & ~(size_t) 3);
}

static unsigned limit(void)
{
	return FS->blocksize - (ext2fs_has_feature_metadata_csum(FS->super) ?
				 (unsigned) sizeof(struct ext2_dir_entry_tail) : 0);
}

static int read_block(ext2_ino_t dir, blk64_t pblk, char *buf)
{
	errcode_t err = ext2fs_read_dir_block4(FS, pblk, buf, 0, dir);

	return err ? gc_fail_ext2(err, "reading a block of directory %u", dir) : 0;
}

static int write_block(ext2_ino_t dir, blk64_t pblk, char *buf)
{
	errcode_t err = ext2fs_write_dir_block4(FS, pblk, buf, 0, dir);

	return err ? gc_fail_ext2(err, "writing a block of directory %u", dir) : 0;
}

/* The block's entries, deleted ones (inode 0) too. */
static int parse(ext2_ino_t dir, const char *buf, struct dent **out, size_t *count)
{
	unsigned off = 0, lim = limit();
	struct dent *d = NULL;
	size_t n = 0, cap = 0;

	while (off < lim) {
		struct ext2_dir_entry *e = (struct ext2_dir_entry *) (buf + off);
		unsigned rec_len, name_len = ext2fs_dirent_name_len(e);

		if (ext2fs_get_rec_len(FS, e, &rec_len) || rec_len < 8 || rec_len % 4 ||
		    off + rec_len > lim || name_len + 8 > rec_len) {
			free(d);
			return gc_fail("fs_errors", "a damaged block in directory %u", dir);
		}
		if (n == cap) {
			cap = cap ? cap * 2 : 32;
			d = realloc(d, cap * sizeof(*d));
			if (!d) {
				fputs("gizlet-card: out of memory\n", stderr);
				exit(1);
			}
		}
		d[n].off = off;
		d[n].rec_len = rec_len;
		d[n].name_len = name_len;
		d[n].ino = e->inode;
		d[n].ftype = ext2fs_dirent_file_type(e);
		memcpy(d[n].name, e->name, name_len);
		d[n].name[name_len] = 0;
		n++;
		off += rec_len;
	}
	*out = d;
	*count = n;
	return 0;
}

/* Lays out entries (deleted ones skipped) packed, the last one taking the
 * rest of the block, then the checksum tail. */
static int build(char *buf, const struct dent *d, size_t n)
{
	unsigned off = 0, lim = limit(), total = 0;
	size_t i, last = n;

	for (i = 0; i < n; i++)
		if (d[i].ino) {
			total += dirblk_need(d[i].name_len);
			last = i;
		}
	if (total > lim)
		return -1;
	memset(buf, 0, FS->blocksize);
	if (last == n) {
		struct ext2_dir_entry *e = (struct ext2_dir_entry *) buf;

		ext2fs_set_rec_len(FS, lim, e);
	}
	for (i = 0; i < n; i++) {
		struct ext2_dir_entry *e = (struct ext2_dir_entry *) (buf + off);
		unsigned rec_len;

		if (!d[i].ino)
			continue;
		rec_len = i == last ? lim - off : dirblk_need(d[i].name_len);
		e->inode = d[i].ino;
		ext2fs_dirent_set_name_len(e, (int) d[i].name_len);
		ext2fs_dirent_set_file_type(e, d[i].ftype);
		memcpy(e->name, d[i].name, d[i].name_len);
		ext2fs_set_rec_len(FS, rec_len, e);
		off += rec_len;
	}
	if (lim < FS->blocksize)
		ext2fs_initialize_dirent_tail(FS, (struct ext2_dir_entry_tail *) (buf + lim));
	return 0;
}

static unsigned room_of(const struct dent *d, size_t n)
{
	unsigned used = 0;
	size_t i;

	for (i = 0; i < n; i++)
		if (d[i].ino)
			used += dirblk_need(d[i].name_len);
	return used >= limit() ? 0 : limit() - used;
}

int dirblk_indexed(ext2_ino_t dir, int *indexed)
{
	struct ext2_inode_large inode;

	if (fsx_read_inode(dir, &inode))
		return -1;
	if (inode.i_flags & EXT4_INLINE_DATA_FL)
		return gc_fail("unsupported", "directory %u holds inline data", dir);
	*indexed = (inode.i_flags & EXT2_INDEX_FL) != 0;
	return 0;
}

/* The directory's blocks that hold entries, in order: holes, and an
 * indexed directory's root and index node blocks, left out. */
int dirblk_list(ext2_ino_t dir, blk64_t **out, size_t *count)
{
	struct ext2_inode_large inode;
	blk64_t *b, lblk, nblk;
	size_t n = 0;
	int indexed;
	char *buf;

	if (fsx_read_inode(dir, &inode))
		return -1;
	indexed = (inode.i_flags & EXT2_INDEX_FL) != 0;
	nblk = EXT2_I_SIZE(&inode) / FS->blocksize;
	b = gc_xmalloc((nblk ? nblk : 1) * sizeof(*b));
	buf = gc_xmalloc(FS->blocksize);
	for (lblk = indexed ? 1 : 0; lblk < nblk; lblk++) {
		blk64_t p = 0;
		errcode_t err = ext2fs_bmap2(FS, dir, (struct ext2_inode *) &inode, NULL, 0,
					     lblk, NULL, &p);

		if (!err && p && indexed) {
			struct ext2_dir_entry *e = (struct ext2_dir_entry *) buf;
			unsigned rec_len;

			err = io_channel_read_blk64(FS->io, p, 1, buf);
			if (!err && !e->inode && !ext2fs_get_rec_len(FS, e, &rec_len) &&
			    rec_len == FS->blocksize && !ext2fs_dirent_name_len(e))
				continue;	/* an index node */
		}
		if (err) {
			free(b);
			free(buf);
			return gc_fail_ext2(err, "mapping directory %u", dir);
		}
		if (p)
			b[n++] = p;
	}
	free(buf);
	*out = b;
	*count = n;
	return 0;
}

/* The block holding `name`, and the room it would have once compacted. */
int dirblk_find(ext2_ino_t dir, const char *name, blk64_t *pblk, unsigned *room)
{
	char *buf = gc_xmalloc(FS->blocksize);
	blk64_t *blocks;
	size_t nb, b;
	int rc = 1;

	if (dirblk_list(dir, &blocks, &nb)) {
		free(buf);
		return -1;
	}
	for (b = 0; b < nb && rc == 1; b++) {
		struct dent *d;
		size_t n, i;

		if (read_block(dir, blocks[b], buf) || parse(dir, buf, &d, &n)) {
			rc = -1;
			break;
		}
		for (i = 0; i < n; i++)
			if (d[i].ino && !strcmp(d[i].name, name) && strlen(name) == d[i].name_len) {
				*pblk = blocks[b];
				if (room)
					*room = room_of(d, n);
				rc = 0;
				break;
			}
		free(d);
	}
	free(blocks);
	free(buf);
	if (rc == 1)
		return gc_fail("not_found", "%s is not in directory %u", name, dir);
	return rc;
}

/* The room of every block, compacted, the largest found first. */
int dirblk_largest_room(ext2_ino_t dir, blk64_t *pblk, unsigned *room)
{
	char *buf = gc_xmalloc(FS->blocksize);
	blk64_t *blocks;
	size_t nb, b;
	int rc = 0;

	*room = 0;
	*pblk = 0;
	if (dirblk_list(dir, &blocks, &nb)) {
		free(buf);
		return -1;
	}
	for (b = 0; b < nb; b++) {
		struct dent *d;
		size_t n;
		unsigned r;

		if (read_block(dir, blocks[b], buf) || parse(dir, buf, &d, &n)) {
			rc = -1;
			break;
		}
		r = room_of(d, n);
		if (r > *room) {
			*room = r;
			*pblk = blocks[b];
		}
		free(d);
	}
	free(blocks);
	free(buf);
	return rc;
}

/* Adds an entry to the block pblk in one write: in a deleted or slack slot
 * when there is one, else with the block repacked; 1 when it has no room. */
int dirblk_insert(ext2_ino_t dir, blk64_t pblk, const char *name, ext2_ino_t ino, int ftype)
{
	char *buf = gc_xmalloc(FS->blocksize);
	unsigned need = dirblk_need(strlen(name));
	struct dent *d, *nd;
	size_t n, i;
	int rc = -1;

	if (read_block(dir, pblk, buf) || parse(dir, buf, &d, &n)) {
		free(buf);
		return -1;
	}
	for (i = 0; i < n; i++) {
		unsigned used = d[i].ino ? dirblk_need(d[i].name_len) : 0;
		struct ext2_dir_entry *e;

		if (d[i].rec_len - used < need || (!d[i].ino && d[i].rec_len < need))
			continue;
		if (used) {
			/* Split: the old entry keeps what it needs. */
			e = (struct ext2_dir_entry *) (buf + d[i].off);
			ext2fs_set_rec_len(FS, used, e);
			e = (struct ext2_dir_entry *) (buf + d[i].off + used);
			memset(e, 0, d[i].rec_len - used);
			ext2fs_set_rec_len(FS, d[i].rec_len - used, e);
		} else {
			e = (struct ext2_dir_entry *) (buf + d[i].off);
		}
		e->inode = ino;
		ext2fs_dirent_set_name_len(e, (int) strlen(name));
		ext2fs_dirent_set_file_type(e, ftype);
		memcpy(e->name, name, strlen(name));
		rc = write_block(dir, pblk, buf);
		goto out;
	}
	nd = gc_xmalloc((n + 1) * sizeof(*nd));
	memcpy(nd, d, n * sizeof(*nd));
	nd[n].ino = ino;
	nd[n].name_len = (unsigned) strlen(name);
	nd[n].ftype = ftype;
	memcpy(nd[n].name, name, nd[n].name_len + 1);
	rc = build(buf, nd, n + 1) ? 1 : write_block(dir, pblk, buf);
	free(nd);
out:
	free(d);
	free(buf);
	return rc;
}

/* `from` takes the name `to` (which must be free) in one write. */
int dirblk_rename(ext2_ino_t dir, const char *from, const char *to)
{
	char *buf = gc_xmalloc(FS->blocksize);
	size_t to_len = strlen(to), n, i;
	struct dent *d;
	blk64_t pblk;
	int rc = -1;

	if (dirblk_find(dir, from, &pblk, NULL)) {
		free(buf);
		return -1;
	}
	if (read_block(dir, pblk, buf) || parse(dir, buf, &d, &n)) {
		free(buf);
		return -1;
	}
	for (i = 0; i < n; i++)
		if (d[i].ino && !strcmp(d[i].name, from) && strlen(from) == d[i].name_len)
			break;
	if (i == n) {
		gc_fail("not_found", "%s vanished from directory %u", from, dir);
		goto out;
	}
	if (d[i].rec_len >= dirblk_need(to_len)) {
		struct ext2_dir_entry *e = (struct ext2_dir_entry *) (buf + d[i].off);

		memset(e->name, 0, d[i].name_len);
		memcpy(e->name, to, to_len);
		ext2fs_dirent_set_name_len(e, (int) to_len);
	} else {
		d[i].name_len = (unsigned) to_len;
		memcpy(d[i].name, to, to_len + 1);
		if (build(buf, d, n)) {
			gc_fail("unsupported",
				"no room to rename %s to %s in its directory block", from, to);
			goto out;
		}
	}
	rc = write_block(dir, pblk, buf);
out:
	free(d);
	free(buf);
	return rc;
}

/* The entries a and b exchange their inodes and types, in one write; 1 when
 * they are not in one block. */
int dirblk_swap(ext2_ino_t dir, const char *a, const char *b)
{
	char *buf = gc_xmalloc(FS->blocksize);
	blk64_t pa, pb;
	struct dent *d;
	size_t n, i, ia = (size_t) -1, ib = (size_t) -1;
	int rc = -1;

	if (dirblk_find(dir, a, &pa, NULL) || dirblk_find(dir, b, &pb, NULL)) {
		free(buf);
		return -1;
	}
	if (pa != pb) {
		free(buf);
		return 1;
	}
	if (read_block(dir, pa, buf) || parse(dir, buf, &d, &n)) {
		free(buf);
		return -1;
	}
	for (i = 0; i < n; i++) {
		if (d[i].ino && !strcmp(d[i].name, a) && strlen(a) == d[i].name_len)
			ia = i;
		if (d[i].ino && !strcmp(d[i].name, b) && strlen(b) == d[i].name_len)
			ib = i;
	}
	if (ia != (size_t) -1 && ib != (size_t) -1) {
		struct ext2_dir_entry *ea = (struct ext2_dir_entry *) (buf + d[ia].off);
		struct ext2_dir_entry *eb = (struct ext2_dir_entry *) (buf + d[ib].off);

		ea->inode = d[ib].ino;
		ext2fs_dirent_set_file_type(ea, d[ib].ftype);
		eb->inode = d[ia].ino;
		ext2fs_dirent_set_file_type(eb, d[ia].ftype);
		rc = write_block(dir, pa, buf);
	} else {
		gc_fail("not_found", "%s or %s vanished from directory %u", a, b, dir);
	}
	free(d);
	free(buf);
	return rc;
}

/* A block with at least `need` bytes of room, compacted; the directory
 * grows by an empty block when none has. */
int dirblk_pick(ext2_ino_t dir, unsigned need, blk64_t *pblk)
{
	unsigned room;
	errcode_t err;

	if (dirblk_largest_room(dir, pblk, &room))
		return -1;
	if (room >= need && *pblk)
		return 0;
	err = ext2fs_expand_dir(FS, dir);
	if (err)
		return gc_fail_ext2(err, "growing directory %u", dir);
	if (dirblk_largest_room(dir, pblk, &room))
		return -1;
	if (room < need || !*pblk)
		return gc_fail("no_space", "no room in directory %u", dir);
	return 0;
}

/* Makes an indexed directory linear: its root block rewritten as a plain
 * block holding . and .., then any index node blocks emptied, then the
 * index flag cleared. */
int dirblk_unindex(ext2_ino_t dir)
{
	struct ext2_inode_large inode;
	char *buf = gc_xmalloc(FS->blocksize);
	blk64_t *blocks;
	size_t nb, b;
	struct dent dots[2];
	ext2_ino_t parent;
	unsigned rec_len;

	if (fsx_read_inode(dir, &inode)) {
		free(buf);
		return -1;
	}
	if (!(inode.i_flags & EXT2_INDEX_FL)) {
		free(buf);
		return 0;
	}
	nb = EXT2_I_SIZE(&inode) / FS->blocksize;
	blocks = gc_xmalloc((nb ? nb : 1) * sizeof(*blocks));
	for (b = 0; b < nb; b++) {
		errcode_t err = ext2fs_bmap2(FS, dir, (struct ext2_inode *) &inode, NULL, 0,
					     b, NULL, &blocks[b]);

		if (err || !blocks[b]) {
			free(blocks);
			free(buf);
			return gc_fail("fs_errors", "directory %u has a hole", dir);
		}
	}
	if (!nb || read_block(dir, blocks[0], buf)) {
		free(blocks);
		free(buf);
		return gc_fail("fs_errors", "directory %u has no root block", dir);
	}
	parent = ((struct ext2_dir_entry *) (buf + 12))->inode;
	memset(dots, 0, sizeof(dots));
	dots[0].ino = dir;
	dots[0].name_len = 1;
	dots[0].ftype = EXT2_FT_DIR;
	strcpy(dots[0].name, ".");
	dots[1].ino = parent;
	dots[1].name_len = 2;
	dots[1].ftype = EXT2_FT_DIR;
	strcpy(dots[1].name, "..");
	if (build(buf, dots, 2) || write_block(dir, blocks[0], buf))
		goto fail;
	for (b = 1; b < nb; b++) {
		struct ext2_dir_entry *e = (struct ext2_dir_entry *) buf;
		errcode_t err = io_channel_read_blk64(FS->io, blocks[b], 1, buf);

		if (err) {
			gc_fail_ext2(err, "reading directory %u", dir);
			goto fail;
		}
		if (e->inode || ext2fs_get_rec_len(FS, e, &rec_len) || rec_len != FS->blocksize ||
		    ext2fs_dirent_name_len(e))
			continue;
		/* An index node: an empty plain block from now on. */
		if (build(buf, NULL, 0) || write_block(dir, blocks[b], buf))
			goto fail;
	}
	free(blocks);
	free(buf);
	if (fsx_read_inode(dir, &inode))
		return -1;
	inode.i_flags &= ~EXT2_INDEX_FL;
	return fsx_write_inode(dir, &inode);
fail:
	free(blocks);
	free(buf);
	return -1;
}
