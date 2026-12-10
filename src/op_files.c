/*
 * gizlet-card: the file browser operations ls, get, put and rm, limited
 * to profiles/<id>/home and below. Symbolic links and special files are
 * never shown, followed or copied.
 *
 * Copyright (C) 2026 Gizlet contributors. GPL-2.0; see LICENSE.
 */
#include "gc.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#define PART_SUFFIX ".gizlet-part"

/* ---- paths ---- */

/* profiles/<id>/home[/...]: relative, no empty, "." or ".." component. */
static int home_path(const char *path, int allow_home)
{
	const char *p = path;
	int n = 0;

	if (!path || !*path)
		return gc_fail("forbidden", "no path");
	if (!gc_utf8_valid(path, strlen(path)) || path[0] == '/')
		return gc_fail("forbidden", "%s is not a relative path", path);
	for (;;) {
		const char *slash = strchr(p, '/');
		size_t len = slash ? (size_t) (slash - p) : strlen(p);

		if (len == 0 || len > 255 || (len == 1 && p[0] == '.') ||
		    (len == 2 && p[0] == '.' && p[1] == '.'))
			return gc_fail("forbidden", "%s: bad path component", path);
		if (n == 0 && (len != 8 || strncmp(p, "profiles", 8)))
			return gc_fail("forbidden", "%s is outside the home folders", path);
		if (n == 1 && p[0] == '.')
			return gc_fail("forbidden", "%s is outside the home folders", path);
		if (n == 2 && (len != 4 || strncmp(p, "home", 4)))
			return gc_fail("forbidden", "%s is outside the home folders", path);
		n++;
		if (!slash)
			break;
		p = slash + 1;
	}
	if (n < 3)
		return gc_fail("forbidden", "%s is outside the home folders", path);
	if (n == 3 && !allow_home)
		return gc_fail("forbidden", "the home folder itself cannot be removed");
	return 0;
}

static int resolve(const char *path, ext2_ino_t *ino,
		   struct ext2_inode_large *inode)
{
	if (fsx_walk(path, ino) || fsx_read_inode(*ino, inode))
		return -1;
	if (LINUX_S_ISLNK(inode->i_mode))
		return gc_fail("forbidden", "%s is a symbolic link", path);
	return 0;
}

static int resolve_dir(const char *path, ext2_ino_t *ino)
{
	struct ext2_inode_large inode;

	if (resolve(path, ino, &inode))
		return -1;
	if (!LINUX_S_ISDIR(inode.i_mode))
		return gc_fail("invalid", "%s is not a folder", path);
	return 0;
}

static int is_part(const char *name)
{
	size_t n = strlen(name), k = strlen(PART_SUFFIX);

	return name[0] == '.' && n > k && !strcmp(name + n - k, PART_SUFFIX);
}

static const char *arg_string(const cJSON *args, const char *key)
{
	return cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(args, key));
}

/* ---- ls ---- */

int op_ls(const cJSON *args, cJSON **result)
{
	const char *path = arg_string(args, "path");
	struct fsx_entry *e;
	size_t n, i;
	ext2_ino_t dir;
	cJSON *list;

	if (home_path(path, 1) || card_open() || resolve_dir(path, &dir) ||
	    fsx_list(dir, &e, &n))
		return -1;
	*result = cJSON_CreateObject();
	list = cJSON_AddArrayToObject(*result, "entries");
	for (i = 0; i < n; i++) {
		struct ext2_inode_large inode;
		int is_dir;
		cJSON *item;

		if (is_part(e[i].name) || !gc_utf8_valid(e[i].name, strlen(e[i].name)))
			continue;
		if (fsx_read_inode(e[i].ino, &inode)) {
			fsx_free_list(e, n);
			cJSON_Delete(*result);
			*result = NULL;
			return -1;
		}
		is_dir = LINUX_S_ISDIR(inode.i_mode);
		if (!is_dir && !LINUX_S_ISREG(inode.i_mode))
			continue;
		item = cJSON_CreateObject();
		cJSON_AddStringToObject(item, "name", e[i].name);
		cJSON_AddStringToObject(item, "type", is_dir ? "dir" : "file");
		cJSON_AddItemToObject(item, "bytes",
				      gc_num(is_dir ? 0 : (long long) EXT2_I_SIZE(&inode)));
		cJSON_AddItemToObject(item, "mtime", gc_num(fsx_inode_mtime(&inode)));
		cJSON_AddItemToArray(list, item);
	}
	fsx_free_list(e, n);
	return 0;
}

/* ---- a set of strings, for name collisions ---- */

struct strset {
	char **slot;
	size_t cap, n;
};

static unsigned long hash_str(const char *s)
{
	unsigned long h = 2166136261u;

	while (*s)
		h = (h ^ (unsigned char) *s++) * 16777619u;
	return h;
}

static int strset_has(const struct strset *s, const char *k)
{
	size_t i;

	if (!s->cap)
		return 0;
	for (i = hash_str(k) % s->cap; s->slot[i]; i = (i + 1) % s->cap)
		if (!strcmp(s->slot[i], k))
			return 1;
	return 0;
}

static void strset_add(struct strset *s, char *k)
{
	size_t i;

	if ((s->n + 1) * 2 > s->cap) {
		struct strset bigger = { NULL, s->cap ? s->cap * 2 : 64, 0 };

		bigger.slot = calloc(bigger.cap, sizeof(char *));
		if (!bigger.slot) {
			fputs("gizlet-card: out of memory\n", stderr);
			exit(1);
		}
		for (i = 0; i < s->cap; i++)
			if (s->slot[i])
				strset_add(&bigger, s->slot[i]);
		free(s->slot);
		*s = bigger;
	}
	for (i = hash_str(k) % s->cap; s->slot[i]; i = (i + 1) % s->cap)
		if (!strcmp(s->slot[i], k)) {
			free(k);
			return;
		}
	s->slot[i] = k;
	s->n++;
}

static void strset_free(struct strset *s)
{
	size_t i;

	for (i = 0; i < s->cap; i++)
		free(s->slot[i]);
	free(s->slot);
	s->slot = NULL;
	s->cap = s->n = 0;
}

/* ---- get ---- */

struct get_ctx {
	int windows;
	unsigned long long files, bytes, skipped;
	uint64_t done, total;
	struct host_file *out;
	const char *label;
};

static int usable(const struct fsx_entry *e, const struct ext2_inode_large *inode)
{
	return !is_part(e->name) && gc_utf8_valid(e->name, strlen(e->name)) &&
	       (LINUX_S_ISREG(inode->i_mode) || LINUX_S_ISDIR(inode->i_mode));
}

static int measure(ext2_ino_t dir, struct get_ctx *g, int depth)
{
	struct fsx_entry *e;
	size_t n, i;
	int rc = 0;

	if (depth > 256)
		return gc_fail("invalid", "folders nested too deeply");
	if (fsx_list(dir, &e, &n))
		return -1;
	for (i = 0; i < n && !rc; i++) {
		struct ext2_inode_large inode;

		if (is_part(e[i].name))
			continue;
		if (fsx_read_inode(e[i].ino, &inode)) {
			rc = -1;
			break;
		}
		if (LINUX_S_ISREG(inode.i_mode))
			g->total += EXT2_I_SIZE(&inode);
		else if (LINUX_S_ISDIR(inode.i_mode))
			rc = measure(e[i].ino, g, depth + 1);
	}
	fsx_free_list(e, n);
	return rc;
}

static int write_out(void *priv, const void *data, size_t len)
{
	struct get_ctx *g = priv;

	if (gc_check_stop())
		return -1;
	if (host_write(g->out, data, len))
		return -1;
	g->done += len;
	gc_progress(g->done, g->total, g->label);
	return 0;
}

static int get_file(ext2_ino_t ino, struct ext2_inode_large *inode,
		    const char *dest, const char *label, struct get_ctx *g)
{
	int rc;

	g->out = host_create(dest);
	if (!g->out)
		return host_fail("creating", dest);
	g->label = label;
	rc = fsx_read_data(ino, inode, write_out, g);
	if (host_close(g->out) && !rc)
		rc = host_fail("writing", dest);
	g->out = NULL;
	if (rc) {
		host_remove_file(dest);
		return -1;
	}
	host_set_mtime(dest, fsx_inode_mtime(inode), 0);
	g->files++;
	g->bytes += EXT2_I_SIZE(inode);
	return 0;
}

struct out_name {
	size_t index;
	char *name;
};

static int get_dir(ext2_ino_t dir, struct ext2_inode_large *self,
		   const char *dest, struct get_ctx *g, int depth)
{
	struct fsx_entry *e;
	struct ext2_inode_large *inodes;
	char **mapped;
	struct strset all = { NULL, 0, 0 }, taken = { NULL, 0, 0 };
	size_t n, i;
	int rc = 0;

	if (depth > 256)
		return gc_fail("invalid", "folders nested too deeply");
	if (host_mkdir(dest))
		return host_fail("creating", dest);
	if (fsx_list(dir, &e, &n))
		return -1;
	inodes = gc_xmalloc((n ? n : 1) * sizeof(*inodes));
	mapped = calloc(n ? n : 1, sizeof(char *));
	for (i = 0; i < n && !rc; i++) {
		rc = fsx_read_inode(e[i].ino, &inodes[i]);
		if (rc || !usable(&e[i], &inodes[i])) {
			if (!rc && !is_part(e[i].name))
				g->skipped++;
			continue;
		}
		mapped[i] = g->windows ? names_windows(e[i].name) : gc_strdup(e[i].name);
		strset_add(&all, names_fold(mapped[i]));
	}
	/* Names that differ only in case (or, on macOS, normalization) are
	 * one name to the computer: the second gets " (2)" and so on, never
	 * a name a later entry has. */
	for (i = 0; i < n && !rc; i++) {
		int is_dir;
		char *key, *name, *path;
		unsigned k;

		if (!mapped[i])
			continue;
		is_dir = LINUX_S_ISDIR(inodes[i].i_mode);
		name = gc_strdup(mapped[i]);
		key = names_fold(name);
		for (k = 2; strset_has(&taken, key); k++) {
			free(name);
			free(key);
			name = names_numbered(mapped[i], k, is_dir);
			key = names_fold(name);
			if (strset_has(&all, key)) {
				/* Taken by a later entry; try the next number. */
				free(key);
				key = names_fold(mapped[i]);
			}
		}
		strset_add(&taken, key);
		path = host_join(dest, name);
		if (is_dir)
			rc = get_dir(e[i].ino, &inodes[i], path, g, depth + 1);
		else
			rc = get_file(e[i].ino, &inodes[i], path, name, g);
		free(path);
		free(name);
	}
	for (i = 0; i < n; i++)
		free(mapped[i]);
	free(mapped);
	free(inodes);
	strset_free(&all);
	strset_free(&taken);
	fsx_free_list(e, n);
	if (!rc)
		host_set_mtime(dest, fsx_inode_mtime(self), 1);
	return rc;
}

int op_get(const cJSON *args, cJSON **result)
{
	const char *path = arg_string(args, "path");
	const char *dest = arg_string(args, "dest");
	const char *names = arg_string(args, "names");
	struct ext2_inode_large inode;
	struct get_ctx g;
	ext2_ino_t ino;
	int rc;

	memset(&g, 0, sizeof(g));
#ifdef _WIN32
	g.windows = 1;
#endif
	if (names) {
		if (!strcmp(names, "windows"))
			g.windows = 1;
		else if (!strcmp(names, "macos"))
			g.windows = 0;
		else
			return gc_fail("invalid", "names must be windows or macos");
	}
	if (!dest || !*dest)
		return gc_fail("invalid", "no dest");
	if (home_path(path, 1) || card_open() || resolve(path, &ino, &inode))
		return -1;
	if (host_exists(dest))
		return gc_fail("exists", "%s already exists", dest);
	if (LINUX_S_ISREG(inode.i_mode)) {
		g.total = EXT2_I_SIZE(&inode);
		rc = get_file(ino, &inode, dest, host_basename(dest), &g);
	} else if (LINUX_S_ISDIR(inode.i_mode)) {
		rc = measure(ino, &g, 0) || get_dir(ino, &inode, dest, &g, 0);
	} else {
		return gc_fail("forbidden", "%s is not a file or folder", path);
	}
	if (rc)
		return -1;
	*result = cJSON_CreateObject();
	cJSON_AddItemToObject(*result, "files", gc_num((long long) g.files));
	cJSON_AddItemToObject(*result, "bytes", gc_num((long long) g.bytes));
	cJSON_AddItemToObject(*result, "skipped", gc_num((long long) g.skipped));
	return 0;
}

/* ---- put ---- */

struct put_item {
	char *src;
	char *name;			/* NFC */
	int is_dir;
	unsigned long long size;
	long long mtime;
	long parent;			/* index, -1 for the top */
	ext2_ino_t ino;			/* directories, once created */
};

struct put_ctx {
	struct put_item *items;
	size_t n, cap;
	cJSON *skipped;
	unsigned long long files, bytes, blocks;
	uint64_t done, total;
};

static int system_name(const char *name)
{
	return !strncmp(name, "._", 2) || !strcmp(name, ".DS_Store") ||
	       !strcasecmp(name, "Thumbs.db") || !strcasecmp(name, "desktop.ini");
}

static void skip(struct put_ctx *p, const char *rel, const char *reason)
{
	cJSON *s = cJSON_CreateObject();

	cJSON_AddStringToObject(s, "path", rel);
	cJSON_AddStringToObject(s, "reason", reason);
	cJSON_AddItemToArray(p->skipped, s);
}

static int scan(struct put_ctx *p, const char *src, const char *host_name,
		const struct host_stat *st, int bad_name, const char *rel,
		long parent, int depth)
{
	struct put_item *it;
	char *nfc;
	long self;

	if (bad_name) {
		skip(p, rel, "special");
		return 0;
	}
	if (system_name(host_name)) {
		skip(p, rel, "system");
		return 0;
	}
	if (st->type == HOST_LINK) {
		skip(p, rel, "link");
		return 0;
	}
	if (st->type != HOST_FILE && st->type != HOST_DIR) {
		skip(p, rel, "special");
		return 0;
	}
	nfc = names_nfc(host_name);
	if (!nfc) {
		skip(p, rel, "special");
		return 0;
	}
	if (strlen(nfc) > 255) {
		free(nfc);
		skip(p, rel, "too_long");
		return 0;
	}
	if (depth > 256) {
		free(nfc);
		return gc_fail("invalid", "folders nested too deeply");
	}
	if (p->n == p->cap) {
		p->cap = p->cap ? p->cap * 2 : 64;
		p->items = realloc(p->items, p->cap * sizeof(*p->items));
		if (!p->items) {
			fputs("gizlet-card: out of memory\n", stderr);
			exit(1);
		}
	}
	it = &p->items[p->n];
	memset(it, 0, sizeof(*it));
	it->src = gc_strdup(src);
	it->name = nfc;
	it->is_dir = st->type == HOST_DIR;
	it->size = it->is_dir ? 0 : st->size;
	it->mtime = st->mtime;
	it->parent = parent;
	self = (long) p->n++;
	if (!it->is_dir) {
		p->total += st->size;
		p->blocks += fsx_blocks_for(st->size);
		return 0;
	}
	p->blocks += 1;
	{
		struct host_entry *list;
		size_t n, i;
		int rc = 0;

		if (host_list(src, &list, &n))
			return -1;
		for (i = 0; i < n && !rc; i++) {
			char *child = host_join(src, list[i].name);
			size_t len = strlen(rel) + strlen(list[i].name) + 2;
			char *sub = gc_xmalloc(len);

			snprintf(sub, len, "%s/%s", rel, list[i].name);
			rc = scan(p, child, list[i].name, &list[i].st, list[i].bad_name,
				  sub, self, depth + 1);
			free(sub);
			free(child);
		}
		host_free_list(list, n);
		return rc;
	}
}

static int exists_in(ext2_ino_t dir, const char *name)
{
	ext2_ino_t ino;

	return !ext2fs_lookup(card.fs, dir, name, strlen(name), NULL, &ino);
}

/* The name itself, or "name (2)", "name (3)", ... whichever is free. */
static char *free_name(ext2_ino_t dir, const char *name, int is_dir)
{
	unsigned k;

	if (!exists_in(dir, name))
		return gc_strdup(name);
	for (k = 2;; k++) {
		char *cand;

		cand = names_numbered(name, k, is_dir);
		if (strlen(cand) <= 255 && !exists_in(dir, cand))
			return cand;
		free(cand);
		if (k > 100000)
			return NULL;
	}
}

/* .<name>.gizlet-part, shortened to fit 255 bytes. */
static char *part_for(const char *name)
{
	size_t n = strlen(name), max = 255 - 1 - strlen(PART_SUFFIX);
	char *p;

	if (n > max) {
		n = max;
		while (n > 0 && ((unsigned char) name[n] & 0xC0) == 0x80)
			n--;
	}
	p = gc_xmalloc(n + strlen(PART_SUFFIX) + 2);
	p[0] = '.';
	memcpy(p + 1, name, n);
	strcpy(p + 1 + n, PART_SUFFIX);
	return p;
}

/* Removes the .<name>.gizlet-part files an interrupted put left anywhere
 * in a home folder; once per home folder and process. Directory entries'
 * file types say which entries are folders, so links are never followed. */
static int clean_parts(ext2_ino_t dir, int depth)
{
	struct fsx_entry *e;
	size_t n, i;
	int rc = 0;

	if (depth > 256)
		return 0;
	if (fsx_list(dir, &e, &n))
		return -1;
	for (i = 0; i < n && !rc; i++) {
		if (is_part(e[i].name))
			rc = fsx_remove(dir, e[i].name);
		else if (e[i].ftype == EXT2_FT_DIR)
			rc = clean_parts(e[i].ino, depth + 1);
	}
	fsx_free_list(e, n);
	return rc;
}

static int clean_home(const char *path)
{
	static ext2_ino_t done[64];
	static size_t ndone;
	char home[512];
	const char *third = path;
	ext2_ino_t ino;
	size_t i;
	int k;

	for (k = 0; k < 3; k++) {
		third = strchr(third, '/');
		if (!third)
			break;
		third++;
	}
	snprintf(home, sizeof(home), "%.*s", third ? (int) (third - path - 1) : (int) strlen(path), path);
	if (resolve_dir(home, &ino))
		return -1;
	for (i = 0; i < ndone; i++)
		if (done[i] == ino)
			return 0;
	if (clean_parts(ino, 0))
		return -1;
	if (ndone < sizeof(done) / sizeof(done[0]))
		done[ndone++] = ino;
	return 0;
}

static int put_items(struct put_ctx *p, ext2_ino_t target)
{
	size_t i;

	for (i = 0; i < p->n; i++) {
		struct put_item *it = &p->items[i];
		ext2_ino_t parent = it->parent < 0 ? target : p->items[it->parent].ino;
		char *name, *part;
		int rc;

		if (gc_check_stop())
			return -1;
		name = free_name(parent, it->name, it->is_dir);
		if (!name)
			return gc_fail("exists", "no free name for %s", it->name);
		if (it->is_dir) {
			rc = fsx_mkdir_owned(parent, name, GC_HOME_DIR_MODE, GC_HOME_UID, GC_HOME_GID,
					     it->mtime, &it->ino);
			free(name);
			if (rc)
				return -1;
			continue;
		}
		part = part_for(name);
		rc = 0;
		if (exists_in(parent, part))
			rc = fsx_remove(parent, part);
		if (!rc)
			rc = fsx_write_from_host(parent, part, GC_HOME_FILE_MODE, GC_HOME_UID,
						 GC_HOME_GID, it->src, it->size,
						 it->mtime, NULL, &p->done, p->total, name);
		if (!rc)
			rc = fsx_rename(parent, part, name);
		free(part);
		free(name);
		if (rc)
			return -1;
		p->files++;
		p->bytes += it->size;
	}
	return 0;
}

int op_put(const cJSON *args, cJSON **result)
{
	const char *src = arg_string(args, "src");
	const char *path = arg_string(args, "path");
	struct put_ctx p;
	struct host_stat st;
	ext2_ino_t target;
	long long needed, free_bytes;
	const char *base;
	size_t i;
	int rc = -1;

	memset(&p, 0, sizeof(p));
	if (!src || !*src)
		return gc_fail("invalid", "no src");
	if (home_path(path, 1) || card_open() || resolve_dir(path, &target))
		return -1;
	if (card_can_write())
		return -1;
	if (host_lstat(src, &st))
		return host_fail("reading", src);
	p.skipped = cJSON_CreateArray();
	base = host_basename(src);
	if (scan(&p, src, base, &st, !gc_utf8_valid(base, strlen(base)), base, -1, 0))
		goto out;
	needed = (long long) p.blocks * card.fs->blocksize;
	free_bytes = card_free_bytes();
	if (p.n && needed > free_bytes) {
		gc_fail_space(needed, free_bytes);
		goto out;
	}
	if (p.n) {
		if (card_begin_write() || clean_home(path))
			goto out;
		rc = put_items(&p, target);
		if (!rc)
			rc = fsx_touch(target);
		{
			struct gc_error saved = gc_err;

			gc_clear_error();
			if (card_flush() && !rc)
				saved = gc_err;
			gc_err = saved;
		}
		if (rc || gc_err.code)
			goto out;
	}
	rc = 0;
	*result = cJSON_CreateObject();
	cJSON_AddItemToObject(*result, "files", gc_num((long long) p.files));
	cJSON_AddItemToObject(*result, "bytes", gc_num((long long) p.bytes));
	cJSON_AddItemToObject(*result, "skipped", p.skipped);
	p.skipped = NULL;
out:
	for (i = 0; i < p.n; i++) {
		free(p.items[i].src);
		free(p.items[i].name);
	}
	free(p.items);
	cJSON_Delete(p.skipped);
	return rc ? -1 : 0;
}

/* ---- rm ---- */

int op_rm(const cJSON *args, cJSON **result)
{
	const char *path = arg_string(args, "path");
	char *parent_path, *slash;
	ext2_ino_t parent, ino;
	int rc;

	if (home_path(path, 0) || card_open())
		return -1;
	parent_path = gc_strdup(path);
	slash = strrchr(parent_path, '/');
	*slash = 0;
	rc = resolve_dir(parent_path, &parent) || fsx_lookup(parent, slash + 1, &ino) ||
	     card_begin_write() || fsx_remove(parent, slash + 1);
	free(parent_path);
	if (card.cleared_valid) {
		struct gc_error saved = gc_err;

		gc_clear_error();
		if (card_flush() && !rc)
			rc = -1, saved = gc_err;
		gc_err = saved;
	}
	if (rc)
		return -1;
	*result = cJSON_CreateObject();
	return 0;
}
