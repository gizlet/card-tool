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

/* The kernel's encoding: low 32 bits, plus two epoch bits in *_extra. */
static void set_times(struct ext2_inode_large *inode, long long atime,
		      long long mtime, long long ctime)
{
	inode->i_atime = (__u32) atime;
	inode->i_mtime = (__u32) mtime;
	inode->i_ctime = (__u32) ctime;
	if (has_extra(inode, EXTRA_END(i_atime_extra)))
		inode->i_atime_extra = epoch_bits(atime);
	if (has_extra(inode, EXTRA_END(i_mtime_extra)))
		inode->i_mtime_extra = epoch_bits(mtime);
	if (has_extra(inode, EXTRA_END(i_ctime_extra)))
		inode->i_ctime_extra = epoch_bits(ctime);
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
	long long now = (long long) time(NULL);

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
			inode->i_crtime_extra = epoch_bits(now);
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
int fsx_mkdir(ext2_ino_t parent, const char *name, int mode, long long mtime,
	      ext2_ino_t *ret)
{
	struct ext2_inode_large inode, slot, pinode;
	long long now = (long long) time(NULL);
	ext2_ino_t ino, existing;
	blk64_t blk = 0;
	char *block = NULL;
	errcode_t err;

	if (!ext2fs_lookup(FS, parent, name, strlen(name), NULL, &existing))
		return gc_fail("exists", "%s already exists", name);
	err = ext2fs_new_inode(FS, parent, LINUX_S_IFDIR | 0755, NULL, &ino);
	if (err)
		return gc_fail_ext2(err, "allocating an inode for %s", name);
	memset(&inode, 0, sizeof(inode));
	err = ext2fs_new_block2(FS, ext2fs_find_inode_goal(FS, ino, (struct ext2_inode *) &inode, 0),
				NULL, &blk);
	if (err)
		return gc_fail_ext2(err, "allocating a block for %s", name);
	ext2fs_inode_alloc_stats2(FS, ino, +1, 1);
	ext2fs_block_alloc_stats2(FS, blk, +1);
	/* The directory block's checksum covers the inode's generation:
	 * keep the one the slot has on the card. */
	memset(&slot, 0, sizeof(slot));
	err = ext2fs_read_inode_full(FS, ino, (struct ext2_inode *) &slot, sizeof(slot));
	if (err) {
		ext2fs_block_alloc_stats2(FS, blk, -1);
		ext2fs_inode_alloc_stats2(FS, ino, -1, 1);
		return gc_fail_ext2(err, "reading inode %u", ino);
	}
	inode.i_mode = LINUX_S_IFDIR | (mode & 07777);
	inode.i_generation = slot.i_generation;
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
	set_times(&inode, now, mtime ? mtime : now, now);
	inode.i_links_count = 0;
	ext2fs_set_dtime(FS, (struct ext2_inode *) &inode);
	if (write_new_inode(ino, &inode))
		goto undo;
	err = ext2fs_new_dir_block(FS, ino, parent, &block);
	if (!err)
		err = ext2fs_write_dir_block4(FS, blk, block, 0, ino);
	ext2fs_free_mem(&block);
	if (!err)
		err = ext2fs_link(FS, parent, name, ino, EXT2_FT_DIR | EXT2FS_LINK_EXPAND);
	if (err) {
		gc_fail_ext2(err, "creating directory %s", name);
		goto undo;
	}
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
	unsigned long long size;
	long long mtime;
	source_fn read;
	void *priv;
	unsigned char *sha;
	uint64_t *done;
	uint64_t total;
	const char *label;
};

static int create_file(struct create_args *a)
{
	struct ext2_inode_large inode;
	unsigned bs = FS->blocksize;
	unsigned long long nblocks = (a->size + bs - 1) / bs, written = 0;
	long long now = (long long) time(NULL);
	struct run *runs = NULL;
	size_t count = 0, i;
	unsigned char *buf = NULL;
	struct sha256 sha;
	ext2_ino_t ino;
	errcode_t err;
	int linked = 0;

	sha256_init(&sha);
	err = ext2fs_new_inode(FS, a->parent, LINUX_S_IFREG | a->mode, NULL, &ino);
	if (err)
		return gc_fail_ext2(err, "allocating an inode for %s", a->name);
	memset(&inode, 0, sizeof(inode));
	inode.i_mode = LINUX_S_IFREG | (a->mode & 07777);
	inode.i_links_count = 1;
	inode.i_extra_isize = sizeof(struct ext2_inode_large) - EXT2_GOOD_OLD_INODE_SIZE;
	set_times(&inode, now, a->mtime ? a->mtime : now, now);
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
	err = ext2fs_link(FS, a->parent, a->name, ino,
			  EXT2_FT_REG_FILE | EXT2FS_LINK_EXPAND);
	if (err) {
		inode.i_links_count = 0;
		ext2fs_set_dtime(FS, (struct ext2_inode *) &inode);
		ext2fs_write_inode_full(FS, ino, (struct ext2_inode *) &inode, sizeof(inode));
		ext2fs_inode_alloc_stats2(FS, ino, -1, 0);
		return gc_fail_ext2(err, "linking %s", a->name);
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

static void stamp(struct ext2_inode_large *inode, long long now)
{
	inode->i_mtime = (__u32) now;
	inode->i_ctime = (__u32) now;
	if (has_extra(inode, EXTRA_END(i_mtime_extra)))
		inode->i_mtime_extra = epoch_bits(now);
	if (has_extra(inode, EXTRA_END(i_ctime_extra)))
		inode->i_ctime_extra = epoch_bits(now);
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

struct rename_ctx {
	const char *from, *to;
	ext2_ino_t ino;
	int done;
};

/* Rewrites the name in place when the new one fits the entry. */
static int rename_cb(struct ext2_dir_entry *dirent, int offset, int blocksize,
		     char *buf, void *priv)
{
	struct rename_ctx *r = priv;
	int len = ext2fs_dirent_name_len(dirent);
	size_t to_len = strlen(r->to);
	unsigned int rec_len;

	(void) offset;
	(void) buf;
	if (dirent->inode != r->ino || (size_t) len != strlen(r->from) ||
	    memcmp(dirent->name, r->from, len))
		return 0;
	if (ext2fs_get_rec_len(FS, dirent, &rec_len) ||
	    rec_len < (unsigned) EXT2_DIR_REC_LEN(to_len) || rec_len > (unsigned) blocksize)
		return DIRENT_ABORT;
	memset(dirent->name, 0, len);
	memcpy(dirent->name, r->to, to_len);
	ext2fs_dirent_set_name_len(dirent, (int) to_len);
	r->done = 1;
	return DIRENT_CHANGED | DIRENT_ABORT;
}

/* `from` gets the name `to`, which is free. */
static int rename_entry(ext2_ino_t dir, const char *from, const char *to,
			ext2_ino_t ino, int ftype)
{
	struct ext2_inode_large d;
	struct rename_ctx r;
	errcode_t err;

	if (fsx_read_inode(dir, &d))
		return -1;
	/* A linear directory: one block write renames it (the new names
	 * are shorter than the part names, so they fit). An indexed one
	 * files entries by name hash and needs a real link. */
	if (!(d.i_flags & (EXT2_INDEX_FL | EXT4_INLINE_DATA_FL))) {
		memset(&r, 0, sizeof(r));
		r.from = from;
		r.to = to;
		r.ino = ino;
		err = ext2fs_dir_iterate(FS, dir, 0, NULL, rename_cb, &r);
		if (err)
			return gc_fail_ext2(err, "renaming %s", from);
		if (r.done)
			return fsx_touch(dir);
	}
	/* Two names for a moment; e2fsck -p fixes a file's link count. */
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
