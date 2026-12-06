/*
 * gizlet-card: stand-ins for libext2fs functions that the vendored files
 * refer to but gizlet-card never reaches.
 *
 * Copyright (C) 2026 Gizlet contributors. GPL-2.0; see LICENSE.
 */
#include "gc.h"

/*
 * mkjournal.c is linked for ext2fs_zero_blocks2(); only its
 * ext2fs_add_journal_inode*() ask whether the filesystem is mounted, to
 * add a journal to a mounted one. gizlet-card never adds a journal.
 */
errcode_t ext2fs_check_mount_point(const char *file, int *mount_flags,
				   char *mtpt, int mtlen)
{
	(void) file;
	(void) mount_flags;
	(void) mtpt;
	(void) mtlen;
	return EXT2_ET_OP_NOT_SUPPORTED;
}

/*
 * Replaces lib/ext2fs/getenv.c. libext2fs reads SOURCE_DATE_EPOCH and
 * E2FSPROGS_FAKE_TIME (timestamps) and E2FSPROGS_BITMAP_STATS from the
 * environment; gizlet-card runs with administrator rights on Windows and
 * ignores them all.
 */
char *ext2fs_safe_getenv(const char *arg)
{
	(void) arg;
	return NULL;
}
