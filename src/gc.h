/*
 * gizlet-card: shared declarations.
 *
 * Copyright (C) 2026 Gizlet contributors. GPL-2.0; see LICENSE.
 */
#ifndef GC_H
#define GC_H

#include "config.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "ext2fs/ext2_fs.h"
#include "ext2fs/ext2fs.h"
#include "cJSON.h"

#define GC_VERSION "0.1.2"
#define GC_DATA_UUID "cef58f4f-a7a3-40ac-9cb3-bd8d89aab65f"

#if defined(__GNUC__)
#define GC_PRINTF(a, b) __attribute__((format(printf, a, b)))
#else
#define GC_PRINTF(a, b)
#endif

/* ---- util.c: errors, output, progress, interruption ---- */

/* The error of the request being served; code NULL while none. */
struct gc_error {
	const char *code;
	char message[1024];
	int has_space;			/* no_space with needed/free */
	long long needed, free;
};
extern struct gc_error gc_err;

void gc_clear_error(void);
int gc_fail(const char *code, const char *fmt, ...) GC_PRINTF(2, 3);
int gc_fail_ext2(errcode_t err, const char *fmt, ...) GC_PRINTF(2, 3);
const char *gc_ext2_code(errcode_t err);
int gc_fail_space(long long needed, long long free_bytes);

/* One JSON line on stdout. */
void gc_emit(cJSON *line);

/* Progress events: {"id":..,"progress":{"done","total","name"}}, in serve
 * mode only, at most a few per second. */
void gc_progress_begin(const cJSON *id);
void gc_progress(uint64_t done, uint64_t total, const char *name);
void gc_progress_end(void);

/* Set by SIGINT/SIGTERM (Ctrl+C/Ctrl+Break on Windows). */
extern volatile int gc_stop_requested;
void gc_install_signal_handlers(void);
int gc_check_stop(void);		/* -1 with "interrupted" once stopped */

cJSON *gc_num(long long v);
char *gc_strdup(const char *s);
void *gc_xmalloc(size_t n);
int gc_utf8_valid(const char *s, size_t len);

/* ---- options ---- */
struct gc_options {
	const char *device;
	int fd;				/* -1 unless --fd */
	long long handle;		/* -1 unless --handle (Windows) */
	long long offset;
	int has_offset;
	int any_uuid;
};
extern struct gc_options gc_opt;

/* ---- disk.c: the card, a file or a device, and libext2fs' io_manager ---- */
int disk_open(void);
int disk_is_open(void);
int disk_writable(void);
long long disk_size(void);
errcode_t disk_read(long long pos, void *buf, size_t len);
errcode_t disk_write(long long pos, const void *buf, size_t len);
errcode_t disk_sync(void);
void disk_close(void);
/* Where the filesystem lives: byte offset, and the end no write may pass
 * (0 for none). */
void disk_set_window(long long base, long long limit);
extern io_manager gc_io_manager;

/* ---- journal.c: journal replay (from debugfs/journal.c) ---- */
errcode_t gc_journal_recover(ext2_filsys *fsp);
errcode_t gc_journal_check(ext2_filsys fs);

/* ---- card.c: the open filesystem ---- */
struct card {
	ext2_filsys fs;
	int is_open;
	const char *state;		/* clean, recovered, interrupted, errors */
	int device_rw;			/* opened read/write */
	int writable;			/* device_rw and state allows writes */
	int cleared_valid;		/* this process cleared EXT2_VALID_FS */
	int checked;			/* a check passed before the first write */
	__u32 features[3];		/* compat, incompat, ro_compat at open */
};
extern struct card card;

int card_open(void);
cJSON *card_open_result(void);
int card_can_write(void);
int card_begin_write(void);
int card_flush(void);
int card_check(cJSON **result, int *ok);
int card_close(cJSON **result);
long long card_free_bytes(void);

/* ---- sha256.c ---- */
struct sha256 {
	uint32_t h[8];
	uint64_t len;
	unsigned char buf[64];
	size_t fill;
};
void sha256_init(struct sha256 *s);
void sha256_update(struct sha256 *s, const void *data, size_t len);
void sha256_final(struct sha256 *s, unsigned char out[32]);
void sha256_hex(const unsigned char d[32], char out[65]);

/* ---- host.c: the computer's filesystem ---- */
enum host_type { HOST_NONE, HOST_FILE, HOST_DIR, HOST_LINK, HOST_OTHER };
struct host_stat {
	enum host_type type;
	unsigned long long size;
	long long mtime;
};
struct host_entry {
	char *name;			/* UTF-8 */
	struct host_stat st;
	int bad_name;			/* not representable as UTF-8 */
};
struct host_file;

int host_lstat(const char *path, struct host_stat *st);
/* Entries of a directory, without . and .., sorted by name. */
int host_list(const char *path, struct host_entry **entries, size_t *count);
void host_free_list(struct host_entry *entries, size_t count);
struct host_file *host_open_read(const char *path);
struct host_file *host_create(const char *path);	/* must not exist */
long long host_read(struct host_file *f, void *buf, size_t len);
int host_write(struct host_file *f, const void *buf, size_t len);
int host_close(struct host_file *f);
int host_mkdir(const char *path);			/* must not exist */
int host_set_mtime(const char *path, long long mtime, int is_dir);
int host_remove_file(const char *path);
char *host_join(const char *dir, const char *name);
const char *host_basename(const char *path);
int host_exists(const char *path);
/* Sets gc_err for the last host error. */
int host_fail(const char *what, const char *path);

/* ---- fsx.c: filesystem helpers on card.fs ---- */
struct fsx_entry {
	char *name;
	ext2_ino_t ino;
	int ftype;			/* EXT2_FT_* from the directory entry */
};
int fsx_list(ext2_ino_t dir, struct fsx_entry **entries, size_t *count);
void fsx_free_list(struct fsx_entry *entries, size_t count);
int fsx_lookup(ext2_ino_t dir, const char *name, ext2_ino_t *ino);
int fsx_read_inode(ext2_ino_t ino, struct ext2_inode_large *inode);
int fsx_write_inode(ext2_ino_t ino, struct ext2_inode_large *inode);
int fsx_walk(const char *path, ext2_ino_t *ino);	/* from /, no symlinks */
int fsx_walk_from(ext2_ino_t start, const char *path, ext2_ino_t *ino);
int fsx_count_tree(ext2_ino_t dir, unsigned long long *count);
int fsx_read_small(ext2_ino_t ino, size_t max, char **data, size_t *len);
cJSON *fsx_read_json(ext2_ino_t dir, const char *name, int *present);
int fsx_mkdir(ext2_ino_t parent, const char *name, int mode, long long mtime,
	      ext2_ino_t *ino);
/* A new regular file filled from a host file, expected to be `size` bytes;
 * linked as `name` in `parent`. Hashes what it wrote. */
int fsx_write_from_host(ext2_ino_t parent, const char *name, int mode,
			const char *src, unsigned long long size,
			long long mtime, unsigned char sha[32],
			uint64_t *done, uint64_t total, const char *label);
int fsx_write_buffer(ext2_ino_t parent, const char *name, int mode,
		     const void *data, size_t len);
/* Reads a file's data in large runs; cb gets consecutive chunks. */
int fsx_read_data(ext2_ino_t ino, struct ext2_inode_large *inode,
		  int (*cb)(void *priv, const void *data, size_t len),
		  void *priv);
int fsx_hash(ext2_ino_t ino, unsigned char sha[32], unsigned long long *size,
	     uint64_t *done, uint64_t total, const char *label);
/* Points `to` at the inode `from` names, replacing what `to` named. */
int fsx_rename(ext2_ino_t dir, const char *from, const char *to);
int fsx_remove(ext2_ino_t dir, const char *name);	/* file or tree */
int fsx_touch(ext2_ino_t dir);			/* mtime and ctime now */
unsigned long long fsx_blocks_for(unsigned long long bytes);
long long fsx_inode_mtime(const struct ext2_inode_large *inode);

/* ---- names.c ---- */
char *names_nfc(const char *s);			/* NULL if invalid UTF-8 */
char *names_fold(const char *s);		/* case- and NFC-folded key */
char *names_windows(const char *s);		/* Windows-safe */
char *names_numbered(const char *name, unsigned n, int is_dir);	/* "a (2).txt" */
int names_valid_component(const char *s);

/* ---- operations ---- */
int op_info(const cJSON *args, cJSON **result);
int op_stage(const cJSON *args, cJSON **result);
int op_ls(const cJSON *args, cJSON **result);
int op_get(const cJSON *args, cJSON **result);
int op_put(const cJSON *args, cJSON **result);
int op_rm(const cJSON *args, cJSON **result);
int op_grow(const cJSON *args, cJSON **result);

#endif /* GC_H */
