/*
 * gizlet-card: opening, checking and closing the data filesystem.
 *
 * Copyright (C) 2026 Gizlet contributors. GPL-2.0; see LICENSE.
 */
#include "gc.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

struct card card;

static const char fs_name[] = "gizlet-card";

static unsigned long le32(const unsigned char *p)
{
	return (unsigned long) p[0] | (unsigned long) p[1] << 8 |
	       (unsigned long) p[2] << 16 | (unsigned long) p[3] << 24;
}

static void format_uuid(const unsigned char *u, char out[37])
{
	static const char hex[] = "0123456789abcdef";
	int i, o = 0;

	for (i = 0; i < 16; i++) {
		if (i == 4 || i == 6 || i == 8 || i == 10)
			out[o++] = '-';
		out[o++] = hex[u[i] >> 4];
		out[o++] = hex[u[i] & 15];
	}
	out[o] = 0;
}

/*
 * Parse and validate an MBR sector. Sets out->valid_sig = 0 (and succeeds)
 * when sector 0 has no 0x55 0xAA MBR signature. When an MBR is present,
 * validates every active partition's bounds against disk_bytes (if known),
 * rejects type-0 entries with stray non-zero bytes, and rejects overlapping
 * partitions.
 */
int gc_mbr_parse(const unsigned char mbr[512], long long disk_bytes,
		 struct gc_mbr *out)
{
	unsigned long long disk_sectors = disk_bytes > 0 ?
		(unsigned long long) (disk_bytes / 512) : 0;
	int i, j;

	memset(out, 0, sizeof(*out));
	if (mbr[510] != 0x55 || mbr[511] != 0xAA)
		return 0;
	out->valid_sig = 1;
	for (i = 0; i < 4; i++) {
		const unsigned char *e = mbr + 446 + 16 * i;
		unsigned char type = e[4];
		unsigned long long start = le32(e + 8);
		unsigned long long sectors = le32(e + 12);

		if (type == 0) {
			int k;

			for (k = 0; k < 16; k++)
				if (e[k] != 0)
					return gc_fail("invalid",
						       "MBR partition %d has type 0 with non-zero bytes",
						       i + 1);
			continue;
		}
		if (start == 0 || sectors == 0)
			return gc_fail("invalid",
				       "MBR partition %d has invalid bounds",
				       i + 1);
		if (disk_sectors > 0 && start + sectors > disk_sectors)
			return gc_fail("invalid",
				       "MBR partition %d extends past the end of the disk",
				       i + 1);
		out->p[i].type = type;
		out->p[i].start = start;
		out->p[i].sectors = sectors;
	}
	for (i = 0; i < 4; i++) {
		unsigned long long end_i;

		if (!out->p[i].type)
			continue;
		end_i = out->p[i].start + out->p[i].sectors;
		for (j = i + 1; j < 4; j++) {
			unsigned long long end_j;

			if (!out->p[j].type)
				continue;
			end_j = out->p[j].start + out->p[j].sectors;
			if (out->p[i].start < end_j && out->p[j].start < end_i)
				return gc_fail("invalid",
					       "MBR partition %d overlaps partition %d",
					       j + 1, i + 1);
		}
	}
	return 0;
}

/*
 * Validate the MBR (when opening a whole disk with --offset >= 512) and return
 * the byte size of the partition starting at `offset` in *part_bytes (0 when
 * there is no MBR or no matching partition). For a Gizlet card opened at
 * partition 3, accepts both 3-partition cards (entry 4 all zeros) and
 * 4-partition cards (entry 4 type 0x07 exFAT, non-overlapping after p3).
 */
static int check_mbr_for_offset(long long offset, long long *part_bytes)
{
	unsigned char mbr[512];
	struct gc_mbr m;
	errcode_t err;
	int i, idx = -1;

	*part_bytes = 0;
	if (offset < 512 || offset % 512)
		return 0;
	err = disk_read(0, mbr, 512);
	if (err)
		return gc_fail_ext2(err, "reading the partition table");
	if (gc_mbr_parse(mbr, disk_size(), &m))
		return -1;
	if (!m.valid_sig)
		return 0;
	for (i = 0; i < 4; i++) {
		if (m.p[i].type &&
		    m.p[i].start * 512ULL == (unsigned long long) offset) {
			idx = i;
			break;
		}
	}
	if (idx == 2 && m.p[3].type != 0) {
		if (m.p[3].type != 0x07)
			return gc_fail("invalid",
				       "MBR partition 4 has unsupported type 0x%02x (expected 0x07)",
				       m.p[3].type);
		if (m.p[3].start < m.p[2].start + m.p[2].sectors)
			return gc_fail("invalid",
				       "MBR partition 4 starts before the end of partition 3");
	}
	if (idx >= 0)
		*part_bytes = (long long) (m.p[idx].sectors * 512ULL);
	return 0;
}

/* After a journal replay the superblock's summary counts can be stale;
 * the kernel and e2fsck take them from the group descriptors. */
static void sync_summary_counts(ext2_filsys fs)
{
	blk64_t free_blocks = 0;
	__u64 free_inodes = 0;
	dgrp_t g;

	for (g = 0; g < fs->group_desc_count; g++) {
		free_blocks += ext2fs_bg_free_blocks_count(fs, g);
		free_inodes += ext2fs_bg_free_inodes_count(fs, g);
	}
	if (free_blocks != ext2fs_free_blocks_count(fs->super) ||
	    free_inodes != fs->super->s_free_inodes_count) {
		ext2fs_free_blocks_count_set(fs->super, free_blocks);
		fs->super->s_free_inodes_count = (__u32) free_inodes;
		ext2fs_mark_super_dirty(fs);
	}
}

static int is_csum_error(errcode_t err)
{
	return err == EXT2_ET_SB_CSUM_INVALID ||
	       err == EXT2_ET_UNKNOWN_CSUM ||
	       err == EXT2_ET_BAD_CRC;
}

int card_open(void)
{
	unsigned char raw[1024];
	long long part, fs_bytes;
	unsigned long blocks_lo, blocks_hi, log_bs, incompat;
	char uuid[37];
	ext2_filsys fs = NULL;
	errcode_t err;
	int flags, recovered = 0, csum_bad = 0, journal_bad = 0;

	if (card.is_open)
		return 0;
	if (disk_open())
		return -1;
	if (gc_opt.offset < 0)
		return gc_fail("invalid", "negative --offset");
	err = disk_read(gc_opt.offset + 1024, raw, sizeof(raw));
	if (err)
		return gc_fail_ext2(err, "reading the superblock");
	if (raw[0x38] != 0x53 || raw[0x39] != 0xEF)
		return gc_fail("invalid", "no ext4 filesystem at offset %lld",
			       gc_opt.offset);
	format_uuid(raw + 0x68, uuid);
	if (!gc_opt.any_uuid && strcmp(uuid, GC_DATA_UUID))
		return gc_fail("invalid",
			       "not a Gizlet data filesystem (UUID %s)", uuid);
	incompat = le32(raw + 0x60);
	blocks_lo = le32(raw + 0x04);
	blocks_hi = (incompat & EXT4_FEATURE_INCOMPAT_64BIT) ? le32(raw + 0x150) : 0;
	log_bs = le32(raw + 0x18);
	if (log_bs > 6)
		return gc_fail("invalid", "bad block size");
	fs_bytes = (long long) (((unsigned long long) blocks_hi << 32 | blocks_lo)
				<< (10 + log_bs));
	if (check_mbr_for_offset(gc_opt.offset, &part))
		return -1;
	if (part && fs_bytes > part)
		return gc_fail("invalid",
			       "the filesystem (%lld bytes) is larger than its partition (%lld bytes)",
			       fs_bytes, part);
	if (gc_opt.offset + fs_bytes > disk_size() && disk_size() > 0)
		return gc_fail("invalid", "the filesystem ends past the end of the disk");
	disk_set_window(gc_opt.offset, fs_bytes);

	flags = EXT2_FLAG_64BITS | EXT2_FLAG_SKIP_MMP;
	if (disk_writable())
		flags |= EXT2_FLAG_RW;
	err = ext2fs_open2(fs_name, NULL, flags, 0, 0, gc_io_manager, &fs);
	if (err && is_csum_error(err)) {
		/* Readable for viewing, never written. */
		flags = (flags & ~EXT2_FLAG_RW) | EXT2_FLAG_IGNORE_CSUM_ERRORS;
		err = ext2fs_open2(fs_name, NULL, flags, 0, 0, gc_io_manager, &fs);
		csum_bad = 1;
	}
	if (err)
		return gc_fail_ext2(err, "opening the filesystem");
	fs->flags |= EXT2_FLAG_MASTER_SB_ONLY;

	if (ext2fs_has_feature_journal_needs_recovery(fs->super)) {
		if (!(fs->flags & EXT2_FLAG_RW)) {
			ext2fs_close_free(&fs);
			return gc_fail("forbidden",
				       "the journal needs to be replayed, which needs a writable card");
		}
		err = gc_journal_recover(&fs);
		if (!fs)
			return gc_fail_ext2(err, "replaying the journal");
		if (err)
			journal_bad = 1;
		else
			sync_summary_counts(fs);
		fs->flags |= EXT2_FLAG_MASTER_SB_ONLY;
		err = ext2fs_flush(fs);
		if (err) {
			ext2fs_close_free(&fs);
			return gc_fail_ext2(err, "writing the replayed filesystem");
		}
		recovered = 1;
	} else if (ext2fs_has_feature_journal(fs->super) && !csum_bad) {
		err = gc_journal_check(fs);
		if (err)
			journal_bad = 1;
		if (fs->flags & EXT2_FLAG_DIRTY)
			ext2fs_flush(fs);
	}

	card.fs = fs;
	card.device_rw = (fs->flags & EXT2_FLAG_RW) != 0;
	if (csum_bad || journal_bad || (fs->super->s_state & EXT2_ERROR_FS))
		card.state = "errors";
	else if (!(fs->super->s_state & EXT2_VALID_FS))
		card.state = "interrupted";
	else
		card.state = recovered ? "recovered" : "clean";
	card.writable = card.device_rw && (!strcmp(card.state, "clean") ||
					   !strcmp(card.state, "recovered"));
	card.cleared_valid = 0;
	card.checked = 0;
	card.write_failed = 0;
	card.features[0] = fs->super->s_feature_compat;
	card.features[1] = fs->super->s_feature_incompat;
	card.features[2] = fs->super->s_feature_ro_compat;
	card.is_open = 1;
	return 0;
}

long long card_free_bytes(void)
{
	ext2_filsys fs = card.fs;
	long long free_blocks, reserved, resv;

	if (!fs)
		return 0;
	free_blocks = (long long) ext2fs_free_blocks_count(fs->super);
	reserved = (long long) ext2fs_r_blocks_count(fs->super);
	/* The kernel also keeps 2% (at most 4096 blocks) for itself; this is
	 * what the handheld reports as available (statvfs f_bavail). */
	resv = 0;
	if (ext2fs_has_feature_extents(fs->super)) {
		resv = (long long) (ext2fs_blocks_count(fs->super) / 50);
		if (resv > 4096)
			resv = 4096;
	}
	free_blocks -= reserved + resv;
	if (free_blocks < 0)
		free_blocks = 0;
	return free_blocks * fs->blocksize;
}

cJSON *card_open_result(void)
{
	cJSON *r = cJSON_CreateObject();
	char uuid[37];

	format_uuid(card.fs->super->s_uuid, uuid);
	cJSON_AddStringToObject(r, "state", card.state);
	cJSON_AddBoolToObject(r, "writable", card.writable);
	cJSON_AddItemToObject(r, "free_bytes", gc_num(card_free_bytes()));
	cJSON_AddItemToObject(r, "block_size", gc_num(card.fs->blocksize));
	cJSON_AddStringToObject(r, "uuid", uuid);
	return r;
}

int card_flush(void)
{
	errcode_t err;

	if (!card.is_open || !card.cleared_valid)
		return 0;
	err = ext2fs_flush(card.fs);
	if (err)
		return gc_fail_ext2(err, "writing filesystem metadata");
	return 0;
}

/* ---- check ---- */

struct check_ctx {
	ext2_filsys fs;
	cJSON *problems;
	unsigned long entries;
	int depth;
};

static void problem(struct check_ctx *c, const char *fmt, ...) GC_PRINTF(2, 3);

static void problem(struct check_ctx *c, const char *fmt, ...)
{
	char buf[512];
	va_list ap;

	if (cJSON_GetArraySize(c->problems) >= 50)
		return;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	cJSON_AddItemToArray(c->problems, cJSON_CreateString(buf));
}

static unsigned popcount8(unsigned char b)
{
	unsigned n = 0;

	while (b) {
		n += b & 1;
		b >>= 1;
	}
	return n;
}

static void check_counts(struct check_ctx *c)
{
	ext2_filsys fs = c->fs;
	unsigned bpg = fs->super->s_blocks_per_group;
	unsigned ipg = fs->super->s_inodes_per_group;
	unsigned char *buf = gc_xmalloc((bpg > ipg ? bpg : ipg) / 8 + 1);
	blk64_t total_free_blocks = 0;
	__u64 total_free_inodes = 0;
	dgrp_t g;

	for (g = 0; g < fs->group_desc_count; g++) {
		blk64_t first = ext2fs_group_first_block2(fs, g);
		blk64_t last = ext2fs_group_last_block2(fs, g);
		unsigned n = (unsigned) (last - first + 1), used = 0, i;
		errcode_t err;

		err = ext2fs_get_block_bitmap_range2(fs->block_map, first, n, buf);
		if (err) {
			problem(c, "group %u: block bitmap: %s", g, error_message(err));
			continue;
		}
		for (i = 0; i < n / 8; i++)
			used += popcount8(buf[i]);
		for (i = n / 8 * 8; i < n; i++)
			used += (buf[i / 8] >> (i % 8)) & 1;
		if (n - used != ext2fs_bg_free_blocks_count(fs, g))
			problem(c, "group %u: %u free blocks in the bitmap, %u in the descriptor",
				g, n - used, ext2fs_bg_free_blocks_count(fs, g));
		total_free_blocks += n - used;

		used = 0;
		err = ext2fs_get_inode_bitmap_range2(fs->inode_map,
						     (__u64) g * ipg + 1, ipg, buf);
		if (err) {
			problem(c, "group %u: inode bitmap: %s", g, error_message(err));
			continue;
		}
		for (i = 0; i < ipg / 8; i++)
			used += popcount8(buf[i]);
		if (ipg - used != ext2fs_bg_free_inodes_count(fs, g))
			problem(c, "group %u: %u free inodes in the bitmap, %u in the descriptor",
				g, ipg - used, ext2fs_bg_free_inodes_count(fs, g));
		total_free_inodes += ipg - used;
	}
	if (total_free_blocks != ext2fs_free_blocks_count(fs->super))
		problem(c, "%llu free blocks in the bitmaps, %llu in the superblock",
			(unsigned long long) total_free_blocks,
			(unsigned long long) ext2fs_free_blocks_count(fs->super));
	if (total_free_inodes != fs->super->s_free_inodes_count)
		problem(c, "%llu free inodes in the bitmaps, %u in the superblock",
			(unsigned long long) total_free_inodes,
			fs->super->s_free_inodes_count);
	free(buf);
}

struct walk_ctx {
	struct check_ctx *c;
	const char *path;
	char **names;
	ext2_ino_t *inos;
	size_t count, cap;
};

static int walk_entry(struct ext2_dir_entry *dirent, int offset, int blocksize,
		      char *buf, void *priv)
{
	struct walk_ctx *w = priv;
	int len = ext2fs_dirent_name_len(dirent);
	char *name;

	(void) offset;
	(void) blocksize;
	(void) buf;
	if ((len == 1 && dirent->name[0] == '.') ||
	    (len == 2 && dirent->name[0] == '.' && dirent->name[1] == '.'))
		return 0;
	if (w->count == w->cap) {
		w->cap = w->cap ? w->cap * 2 : 16;
		w->names = realloc(w->names, w->cap * sizeof(*w->names));
		w->inos = realloc(w->inos, w->cap * sizeof(*w->inos));
		if (!w->names || !w->inos) {
			fputs("gizlet-card: out of memory\n", stderr);
			exit(1);
		}
	}
	name = gc_xmalloc(len + 1);
	memcpy(name, dirent->name, len);
	name[len] = 0;
	w->names[w->count] = name;
	w->inos[w->count++] = dirent->inode;
	return 0;
}

static void walk_tree(struct check_ctx *c, ext2_ino_t dir, const char *path)
{
	struct walk_ctx w;
	errcode_t err;
	size_t i;

	if (c->depth > 64 || c->entries > 200000)
		return;
	memset(&w, 0, sizeof(w));
	w.c = c;
	w.path = path;
	err = ext2fs_dir_iterate(c->fs, dir, 0, NULL, walk_entry, &w);
	if (err)
		problem(c, "%s: %s", path, error_message(err));
	for (i = 0; i < w.count; i++) {
		struct ext2_inode_large inode;
		size_t plen = strlen(path) + strlen(w.names[i]) + 2;
		char *sub = gc_xmalloc(plen);

		snprintf(sub, plen, "%s/%s", path, w.names[i]);
		c->entries++;
		err = ext2fs_read_inode_full(c->fs, w.inos[i],
					     (struct ext2_inode *) &inode,
					     sizeof(inode));
		if (err) {
			problem(c, "%s: %s", sub, error_message(err));
		} else if (!inode.i_links_count) {
			problem(c, "%s: entry for a deleted inode %u", sub, w.inos[i]);
		} else if (LINUX_S_ISDIR(inode.i_mode)) {
			c->depth++;
			walk_tree(c, w.inos[i], sub);
			c->depth--;
		}
		free(sub);
		free(w.names[i]);
	}
	free(w.names);
	free(w.inos);
}

static void check_top(struct check_ctx *c, const char *name)
{
	ext2_ino_t ino;
	struct ext2_inode inode;
	errcode_t err;

	err = ext2fs_lookup(c->fs, EXT2_ROOT_INO, name, strlen(name), NULL, &ino);
	if (err) {
		problem(c, "%s/: %s", name, error_message(err));
		return;
	}
	err = ext2fs_read_inode(c->fs, ino, &inode);
	if (err) {
		problem(c, "%s/: %s", name, error_message(err));
		return;
	}
	if (!LINUX_S_ISDIR(inode.i_mode)) {
		problem(c, "%s is not a directory", name);
		return;
	}
	walk_tree(c, ino, name);
}

int card_check(cJSON **result, int *ok)
{
	struct check_ctx c;
	ext2_filsys fs = NULL;
	errcode_t err;
	dgrp_t g;
	cJSON *r;

	if (card_open())
		return -1;
	if (card_flush())
		return -1;
	memset(&c, 0, sizeof(c));
	c.problems = cJSON_CreateArray();
	err = ext2fs_open2(fs_name, NULL,
			   EXT2_FLAG_64BITS | EXT2_FLAG_SKIP_MMP |
			   EXT2_FLAG_IGNORE_CSUM_ERRORS,
			   0, 0, gc_io_manager, &fs);
	if (err) {
		problem(&c, "the filesystem does not open: %s", error_message(err));
		goto done;
	}
	c.fs = fs;
	if (ext2fs_has_feature_metadata_csum(fs->super) &&
	    !ext2fs_superblock_csum_verify(fs, fs->super))
		problem(&c, "superblock checksum does not match");
	if (fs->super->s_state & EXT2_ERROR_FS)
		problem(&c, "the superblock records filesystem errors");
	if (ext2fs_has_feature_journal_needs_recovery(fs->super))
		problem(&c, "the journal needs recovery");
	err = ext2fs_check_desc(fs);
	if (err)
		problem(&c, "group descriptors: %s", error_message(err));
	for (g = 0; g < fs->group_desc_count; g++)
		if (!ext2fs_group_desc_csum_verify(fs, g))
			problem(&c, "group %u: descriptor checksum does not match", g);
	fs->flags &= ~EXT2_FLAG_IGNORE_CSUM_ERRORS;
	err = ext2fs_read_bitmaps(fs);
	if (err)
		problem(&c, "bitmaps: %s", error_message(err));
	else
		check_counts(&c);
	check_top(&c, "device");
	check_top(&c, "profiles");
	ext2fs_close_free(&fs);
done:
	*ok = cJSON_GetArraySize(c.problems) == 0;
	if (!*ok && card.state && strcmp(card.state, "errors")) {
		card.state = "errors";
		card.writable = 0;
	}
	r = cJSON_CreateObject();
	cJSON_AddBoolToObject(r, "ok", *ok);
	cJSON_AddItemToObject(r, "problems", c.problems);
	*result = r;
	return 0;
}

int card_can_write(void)
{
	if (card_open())
		return -1;
	if (card.write_failed)
		return gc_fail("fs_errors",
			       "an earlier write failed; insert the card in the handheld and start it once");
	if (card.cleared_valid)
		return 0;
	if (!card.device_rw)
		return gc_fail("forbidden", "the card is read-only");
	if (!strcmp(card.state, "interrupted"))
		return gc_fail("interrupted",
			       "an earlier write was cut short; insert the card in the handheld and start it once");
	if (!card.writable)
		return gc_fail("fs_errors",
			       "the data filesystem has errors; insert the card in the handheld and start it once");
	return 0;
}

int card_begin_write(void)
{
	ext2_filsys fs;
	errcode_t err;

	if (card_open())
		return -1;
	if (card.write_failed)
		return gc_fail("fs_errors",
			       "an earlier write failed; insert the card in the handheld and start it once");
	if (card.cleared_valid)
		return 0;
	if (!card.device_rw)
		return gc_fail("forbidden", "the card is read-only");
	if (!strcmp(card.state, "interrupted"))
		return gc_fail("interrupted",
			       "an earlier write was cut short; insert the card in the handheld and start it once");
	if (!card.writable)
		return gc_fail("fs_errors",
			       "the data filesystem has errors; insert the card in the handheld and start it once");
	if (!card.checked) {
		cJSON *r;
		int ok;

		if (card_check(&r, &ok))
			return -1;
		if (!ok) {
			cJSON *first = cJSON_GetArrayItem(cJSON_GetObjectItem(r, "problems"), 0);

			gc_fail("fs_errors", "the data filesystem has errors: %s",
				cJSON_IsString(first) ? first->valuestring : "");
			cJSON_Delete(r);
			return -1;
		}
		cJSON_Delete(r);
		card.checked = 1;
	}
	fs = card.fs;
	err = ext2fs_read_bitmaps(fs);
	if (err)
		return gc_fail_ext2(err, "reading the bitmaps");
	fs->super->s_state &= ~EXT2_VALID_FS;
	ext2fs_mark_super_dirty(fs);
	fs->flags |= EXT2_FLAG_SUPER_ONLY;
	err = ext2fs_flush(fs);
	fs->flags &= ~EXT2_FLAG_SUPER_ONLY;
	/* The superblock is written; the descriptors are not dirty yet. */
	if (err)
		return gc_fail_ext2(err, "clearing the valid flag");
	card.cleared_valid = 1;
	return 0;
}

int card_close(cJSON **result)
{
	ext2_filsys fs;
	errcode_t err;
	cJSON *check = NULL;
	int ok = 1;

	if (card_open())
		return -1;
	fs = card.fs;
	if (card.cleared_valid) {
		if (card_flush())
			return -1;
		if (card_check(&check, &ok))
			return -1;
		if (ok && !card.write_failed) {
			fs->super->s_state |= EXT2_VALID_FS;
			if (fs->super->s_feature_compat != card.features[0] ||
			    fs->super->s_feature_incompat != card.features[1] ||
			    fs->super->s_feature_ro_compat != card.features[2])
				fs->flags &= ~EXT2_FLAG_MASTER_SB_ONLY;
			ext2fs_mark_super_dirty(fs);
			err = ext2fs_flush(fs);
			if (err) {
				cJSON_Delete(check);
				return gc_fail_ext2(err, "restoring the valid flag");
			}
			card.cleared_valid = 0;
		}
	} else if (result) {
		if (card_check(&check, &ok))
			return -1;
	}
	err = ext2fs_close_free(&card.fs);
	disk_sync();
	card.is_open = 0;
	card.fs = NULL;
	card.cleared_valid = 0;
	card.write_failed = 0;
	if (err) {
		cJSON_Delete(check);
		return gc_fail_ext2(err, "closing the filesystem");
	}
	if (result) {
		*result = cJSON_CreateObject();
		cJSON_AddItemToObject(*result, "check", check);
	} else {
		cJSON_Delete(check);
		if (!ok)
			return gc_fail("fs_errors",
				       "the check after writing found problems; insert the card in the handheld and start it once");
	}
	return 0;
}
