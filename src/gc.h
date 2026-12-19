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

#define GC_VERSION "0.7.2"
#define GC_DATA_UUID "cef58f4f-a7a3-40ac-9cb3-bd8d89aab65f"

/*
 * Owners and modes of what gizlet-card writes, as gizlet/os writes them
 * where apps and services no longer run as root. Numbers, not names: the
 * card's base may have no passwd entry for the home user. A handheld that
 * still runs apps as root reads and writes all of it as before.
 */
#define GC_PACKAGES_MODE 0711		/* device/packages/, its apps/ */
#define GC_PACKAGE_DIR_MODE 0755	/* packages/apps/<id>/, its folders */
#define GC_PACKAGE_EXEC_MODE 0755	/* the entry, executable files */
#define GC_PACKAGE_FILE_MODE 0644	/* other package files */
#define GC_HOME_UID 1000		/* profiles/<id>/home/: the home user */
#define GC_HOME_GID 1000		/* and group own what put writes, */
#define GC_HOME_DIR_MODE 02770		/* folders setgid */
#define GC_HOME_FILE_MODE 0660		/* and files */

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
	int has_offset;			/* verify with byte offset on the card */
	long long offset;
	int from_fs;			/* set by gc_fail_ext2 (not a host-side error) */
};
extern struct gc_error gc_err;

void gc_clear_error(void);
int gc_fail(const char *code, const char *fmt, ...) GC_PRINTF(2, 3);
int gc_fail_ext2(errcode_t err, const char *fmt, ...) GC_PRINTF(2, 3);
const char *gc_ext2_code(errcode_t err);
int gc_fail_space(long long needed, long long free_bytes);
int gc_fail_verify(long long offset, const char *fmt, ...) GC_PRINTF(2, 3);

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
void gc_now(long long *sec, long *nsec);
char *gc_strdup(const char *s);
void *gc_xmalloc(size_t n);
int gc_utf8_valid(const char *s, size_t len);
int gc_asset_name_ok(const char *s, size_t len);
int gc_asset_mount_ok(const char *s, size_t len);

/* ---- json.c: JSON as serde_json reads and writes it ---- */
enum { JV_NULL, JV_BOOL, JV_NUM, JV_STR, JV_ARR, JV_OBJ };
enum { JN_U64, JN_I64, JN_F64 };
#define JS_LONE_SURROGATE 1		/* a \u escape of an unpaired surrogate */
#define JS_BAD_UTF8 2			/* raw bytes that are not UTF-8 */
#define JS_BAD_NUMBER 4			/* a number out of an f64's range */
#define JS_TOO_DEEP 8			/* a container past serde_json's 127 */
struct jv {
	int type;
	int boolean;
	int numkind;
	unsigned long long u;
	long long i;
	double f;
	char *str;			/* NUL-terminated; len bytes */
	size_t len;
	int str_flags;
	int ordered;			/* objects: written in this order */
	size_t n;			/* arrays and objects */
	struct jv **items;
	struct jv **keys;		/* objects: JV_STR keys, in order */
};
struct sbuf {
	char *s;
	size_t len, cap;
};
struct jv *json_parse(const void *text, size_t len, char *err, size_t errlen);
void json_free(struct jv *v);
struct jv *json_copy(const struct jv *v);
struct jv *json_new_string(const char *s);
struct jv *json_new_stringn(const char *s, size_t len);
struct jv *json_new_object(int ordered);
struct jv *json_new_array(void);
void json_push(struct jv *obj, struct jv *key, struct jv *item);
struct jv *json_get(const struct jv *obj, const char *key);	/* the last one */
void json_normalize(struct jv *obj);	/* sorted, last of equal keys, ordered */
struct jv *json_new_null(void);
struct jv *json_new_bool(int b);
struct jv *json_new_u64(unsigned long long u);
int json_is_string(const struct jv *v);	/* a string serde accepts as String */
int json_key_is(const struct jv *key, const char *name);
int json_valid_value(const struct jv *v);	/* deserializes as a serde_json Value */
/* serde_json's output; objects as its Map orders them. */
void json_out(struct sbuf *b, const struct jv *v, int pretty, int level);
void json_out_members(struct sbuf *b, const struct jv *const *keys,
		      const struct jv *const *items, size_t n, int pretty, int level);
void sbuf_add(struct sbuf *b, const void *data, size_t n);
void sbuf_free(struct sbuf *b);

/* ---- ustr.c: strings as Rust's standard library treats them ---- */
size_t utf8_next(const unsigned char *s, size_t len, unsigned long *cp);
int uni_white_space(unsigned long c);
/* str::trim: the White_Space characters at both ends dropped. */
const char *rust_trim(const char *s, size_t len, size_t *out_len);
/* str::to_lowercase (full mappings, final sigma). s is UTF-8. */
char *rust_lowercase(const char *s);
/* String::from_utf8_lossy */
char *rust_lossy(const unsigned char *s, size_t len, size_t *out_len);
int rust_eq_ignore_ascii_case(const char *a, const char *b);
int rust_utf8_ok(const void *s, size_t len);	/* str::from_utf8 (NUL allowed) */

/* ---- zip.c: packages, read as the launcher reads them ---- */
struct src {
	/* Bytes at off; *got < len only at the end of the source. */
	int (*pread)(void *priv, unsigned long long off, void *buf, size_t len,
		     size_t *got);
	void *priv;
	unsigned long long size;
};
struct zentry {
	char *name;			/* without a directory's trailing '/' */
	unsigned method;
	unsigned long long compressed, size, local_offset;
	int dir, executable;
};
struct zstream;
int zip_entries(struct src *s, struct zentry **out, size_t *count);
void zip_free_entries(struct zentry *e, size_t count);
/* The entry's data, after its local header (whose name is checked when
 * check_name), inflated; reads end where the launcher's reads end. */
struct zstream *zip_stream(struct src *s, const struct zentry *e, int check_name);
long long zip_read(struct zstream *z, void *buf, size_t len);
void zip_close(struct zstream *z);
const char *zip_name_problem(const char *name);	/* apps.rs name_problem */

/* ---- options ---- */
struct gc_options {
	const char *device;
	int fd;				/* -1 unless --fd */
	long long handle;		/* -1 unless --handle (Windows) */
	long long offset;
	int has_offset;
	int any_uuid;
	long long target_bytes;		/* > 0 when --target-bytes (grow) */
	int has_target_bytes;
	int create_exfat_p4;		/* 1 when --create-exfat-p4 (grow) */
};
extern struct gc_options gc_opt;

/* ---- MBR partition table validation (card.c) ---- */
struct gc_mbr_part {
	unsigned char type;
	unsigned long long start;	/* LBA sectors */
	unsigned long long sectors;	/* sector count */
};
struct gc_mbr {
	struct gc_mbr_part p[4];
	int valid_sig;
};
int gc_mbr_parse(const unsigned char mbr[512], long long disk_bytes,
		 struct gc_mbr *out);

/* ---- exfat.c: minimal exFAT formatter for TF1 partition 4 ---- */
#define EXFAT_MIN_SECTORS 32768LL	/* 16 MiB minimum p4 size */
int exfat_format(long long start_sector, long long volume_sectors,
		 const char *label, const unsigned char mbr_seed[512]);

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
	int write_failed;		/* a write failed with fs_errors or fs I/O */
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
/* Bytes at off; *got < len only at the end of the file. */
int host_pread(void *f, unsigned long long off, void *buf, size_t len, size_t *got);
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
/* fsx_mkdir, owned by uid:gid instead of root. */
int fsx_mkdir_owned(ext2_ino_t parent, const char *name, int mode, unsigned uid,
		    unsigned gid, long long mtime, ext2_ino_t *ino);
/* A new regular file filled from a host file, expected to be `size` bytes,
 * owned by uid:gid; linked as `name` in `parent`. Hashes what it wrote. */
int fsx_write_from_host(ext2_ino_t parent, const char *name, int mode,
			unsigned uid, unsigned gid,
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
void fsx_inode_mtime_ns(const struct ext2_inode_large *inode, long long *sec, long *nsec);
int fsx_set_mtime_ns(ext2_ino_t ino, long long *sec, long *nsec);
int fsx_mkdir_at(ext2_ino_t parent, const char *name, int mode, long long mtime,
		 ext2_ino_t *ino, blk64_t prefer);
/* Links name in dir, in the block prefer when it has room (0: anywhere). */
int fsx_link(ext2_ino_t dir, const char *name, ext2_ino_t ino, int ftype, blk64_t prefer);
/* Hard-links an existing regular file inode into dir, incrementing
 * i_links_count on disk before adding the directory entry. */
int fsx_hardlink(ext2_ino_t dir, const char *name, ext2_ino_t ino, blk64_t prefer);
/* A new regular file of `size` bytes from read(), which returns what it
 * read (less only at the end) or -1; hashed into sha when given. */
int fsx_create(ext2_ino_t parent, const char *name, int mode,
	       unsigned long long size, long long (*read)(void *, void *, size_t),
	       void *priv, unsigned char sha[32], uint64_t *done, uint64_t total,
	       const char *label, blk64_t prefer, ext2_ino_t *ino);
/* The launcher's write_atomic: `<stem>.<pid>.tmp`, then renamed over name,
 * the replacement one block write. Mode 0600, or mode via _mode. */
int fsx_write_atomic(ext2_ino_t dir, const char *name, const void *data, size_t len);
int fsx_write_atomic_mode(ext2_ino_t dir, const char *name, int mode,
			  const void *data, size_t len);
/* Random access to a regular file on the card. */
struct fsx_reader;
int fsx_reader_open(ext2_ino_t ino, struct fsx_reader **r);
unsigned long long fsx_reader_size(struct fsx_reader *r);
int fsx_reader_pread(void *r, unsigned long long off, void *buf, size_t len, size_t *got);
void fsx_reader_close(struct fsx_reader *r);

/* ---- dirblk.c: one directory block at a time ---- */
unsigned dirblk_need(size_t name_len);		/* an entry's bytes */
int dirblk_indexed(ext2_ino_t dir, int *indexed);
int dirblk_list(ext2_ino_t dir, blk64_t **blocks, size_t *count);	/* leaf blocks */
int dirblk_find(ext2_ino_t dir, const char *name, blk64_t *pblk, unsigned *room);
int dirblk_largest_room(ext2_ino_t dir, blk64_t *pblk, unsigned *room);
int dirblk_insert(ext2_ino_t dir, blk64_t pblk, const char *name, ext2_ino_t ino, int ftype);
int dirblk_rename(ext2_ino_t dir, const char *from, const char *to);
int dirblk_swap(ext2_ino_t dir, const char *a, const char *b);
int dirblk_pick(ext2_ino_t dir, unsigned need, blk64_t *pblk);
int dirblk_unindex(ext2_ino_t dir);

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
int op_install(const cJSON *args, cJSON **result);
int op_uninstall(const cJSON *args, cJSON **result);
int op_asset_add(const cJSON *args, cJSON **result);
int op_asset_remove(const cJSON *args, cJSON **result);
/* The profile the handheld mounts next (device/boot-profile, else the
 * oldest), as a new string, or NULL. */
char *install_boot_profile(void);

#endif /* GC_H */
