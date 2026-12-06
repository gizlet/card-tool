/*
 * e2fsck/jfs_user.h includes <blkid/blkid.h> for debugfs, which finds
 * external journal devices with libblkid. gizlet-card supports internal
 * journals only (src/journal.c), so nothing from libblkid is needed.
 */
#ifndef GIZLET_CARD_BLKID_H
#define GIZLET_CARD_BLKID_H
#endif
