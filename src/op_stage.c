/*
 * gizlet-card: the stage operation. Puts packages, offline system updates
 * and plan.json into device/inbox/, where the handheld picks them up at
 * its next boot.
 *
 * Order matters for a write that is cut short: packages are written as
 * .<name>.part and renamed, plan.json last (as plan.json.new, renamed over
 * the old one), then everything the request does not name is deleted.
 * An entry without src names what the inbox already has: it must be
 * there (and match, for a file), is kept as it is and read back.
 *
 * Copyright (C) 2026 Gizlet contributors. GPL-2.0; see LICENSE.
 */
#include "gc.h"

#include <stdlib.h>
#include <string.h>

#define MAX_INBOX_NAME 240		/* leaves room for ".<name>.part" */

struct item {
	char *rel;			/* path below the staged directory */
	char *src;			/* host path */
	int is_dir;
	unsigned long long size;
	unsigned char sha[32];
};

struct entry {
	const char *name;
	const char *src;
	int is_dir;
	unsigned long long size;	/* files */
	unsigned char sha[32];		/* files: expected */
	int existing;			/* no src: keep what the inbox has */
	unsigned long long card_bytes;	/* existing dirs: their files' bytes */
	int on_card;			/* same name and size on the card */
	int keep;
	struct item *items;		/* dirs */
	size_t nitems, cap;
};

struct stage {
	struct entry *e;
	size_t n;
	uint64_t done, total;
	unsigned long long written;
};

static int parse_hex(const char *s, unsigned char out[32])
{
	int i;

	if (!s || strlen(s) != 64)
		return -1;
	for (i = 0; i < 64; i++) {
		char c = s[i];
		int v;

		if (c >= '0' && c <= '9')
			v = c - '0';
		else if (c >= 'a' && c <= 'f')
			v = c - 'a' + 10;
		else if (c >= 'A' && c <= 'F')
			v = c - 'A' + 10;
		else
			return -1;
		if (i % 2)
			out[i / 2] |= (unsigned char) v;
		else
			out[i / 2] = (unsigned char) (v << 4);
	}
	return 0;
}

static int valid_inbox_name(const char *name)
{
	if (!names_valid_component(name) || name[0] == '.' ||
	    strlen(name) > MAX_INBOX_NAME)
		return 0;
	if (!gc_utf8_valid(name, strlen(name)))
		return 0;
	return strcmp(name, "plan.json") && strcmp(name, "plan.json.new") &&
	       strcmp(name, "results.json");
}

static struct entry *find(struct stage *s, const char *name)
{
	size_t i;

	for (i = 0; i < s->n; i++)
		if (!strcmp(s->e[i].name, name))
			return &s->e[i];
	return NULL;
}

static int number_arg(const cJSON *v, unsigned long long *out)
{
	if (!cJSON_IsNumber(v) || v->valuedouble < 0 ||
	    v->valuedouble > 9007199254740992.0 ||
	    v->valuedouble != (double) (unsigned long long) v->valuedouble)
		return -1;
	*out = (unsigned long long) v->valuedouble;
	return 0;
}

/* An entry's src: a host path, or NULL (omitted or null) to keep the
 * entry the inbox already has. */
static int src_arg(const cJSON *it, const char *name, const char **src)
{
	const cJSON *v = cJSON_GetObjectItemCaseSensitive(it, "src");

	*src = NULL;
	if (!v || cJSON_IsNull(v))
		return 0;
	if (!cJSON_IsString(v) || !*v->valuestring)
		return gc_fail("invalid", "%s: bad src", name);
	*src = v->valuestring;
	return 0;
}

static int parse_args(const cJSON *args, struct stage *s, const cJSON **plan)
{
	const cJSON *files = cJSON_GetObjectItemCaseSensitive(args, "files");
	const cJSON *dirs = cJSON_GetObjectItemCaseSensitive(args, "dirs");
	const cJSON *it;
	size_t cap;

	*plan = cJSON_GetObjectItemCaseSensitive(args, "plan");
	if (*plan && cJSON_IsNull(*plan))
		*plan = NULL;
	if (*plan && !cJSON_IsObject(*plan))
		return gc_fail("invalid", "plan must be an object or null");
	if ((files && !cJSON_IsArray(files)) || (dirs && !cJSON_IsArray(dirs)))
		return gc_fail("invalid", "files and dirs must be arrays");
	cap = (size_t) cJSON_GetArraySize(files) + (size_t) cJSON_GetArraySize(dirs);
	s->e = calloc(cap ? cap : 1, sizeof(*s->e));
	s->n = 0;
	cJSON_ArrayForEach(it, files) {
		const char *name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(it, "name"));
		const char *src;
		const char *sha = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(it, "sha256"));
		struct entry *e = &s->e[s->n];

		if (!name || !valid_inbox_name(name))
			return gc_fail("invalid", "bad file name %s", name ? name : "(none)");
		if (find(s, name))
			return gc_fail("invalid", "%s is listed twice", name);
		if (src_arg(it, name, &src))
			return -1;
		if (number_arg(cJSON_GetObjectItemCaseSensitive(it, "size"), &e->size))
			return gc_fail("invalid", "%s: bad size", name);
		if (parse_hex(sha, e->sha))
			return gc_fail("invalid", "%s: bad sha256", name);
		e->name = name;
		e->src = src;
		e->existing = src == NULL;
		s->n++;
	}
	cJSON_ArrayForEach(it, dirs) {
		const char *name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(it, "name"));
		const char *src;
		struct entry *e = &s->e[s->n];

		if (!name || !valid_inbox_name(name))
			return gc_fail("invalid", "bad directory name %s", name ? name : "(none)");
		if (find(s, name))
			return gc_fail("invalid", "%s is listed twice", name);
		if (src_arg(it, name, &src))
			return -1;
		e->name = name;
		e->src = src;
		e->existing = src == NULL;
		e->is_dir = 1;
		s->n++;
	}
	return 0;
}

/* Every package, companion asset pack and system update the plan names
 * must be staged with it. */
static int check_plan(struct stage *s, const cJSON *plan)
{
	const cJSON *schema_v, *changes, *c;
	unsigned long long schema = 1;

	if (!plan)
		return 0;
	schema_v = cJSON_GetObjectItemCaseSensitive(plan, "schema");
	if (schema_v) {
		if (number_arg(schema_v, &schema) || (schema < 1 || schema > 3))
			return gc_fail("invalid", "plan.schema must be 1, 2, or 3");
	}
	changes = cJSON_GetObjectItemCaseSensitive(plan, "changes");
	if (changes && !cJSON_IsArray(changes))
		return gc_fail("invalid", "plan.changes must be an array");
	cJSON_ArrayForEach(c, changes) {
		const char *op = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(c, "op"));
		struct entry *e;

		if (!op)
			return gc_fail("invalid", "a plan change has no op");
		if (!strcmp(op, "install")) {
			const char *file = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(c, "file"));
			const cJSON *size = cJSON_GetObjectItemCaseSensitive(c, "size");
			const char *sha = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(c, "sha256"));
			const cJSON *assets = cJSON_GetObjectItemCaseSensitive(c, "assets");
			unsigned long long n;
			unsigned char d[32];

			e = file ? find(s, file) : NULL;
			if (!e || e->is_dir)
				return gc_fail("invalid", "the plan installs %s, which is not among the files",
					       file ? file : "(none)");
			if (size && (number_arg(size, &n) || n != e->size))
				return gc_fail("invalid", "the plan's size for %s differs from the file's", file);
			if (sha && (parse_hex(sha, d) || memcmp(d, e->sha, 32)))
				return gc_fail("invalid", "the plan's sha256 for %s differs from the file's", file);
			if (assets && !cJSON_IsNull(assets)) {
				const cJSON *a;
				const char *seen_names[8];
				size_t nseen = 0, k;

				if (!cJSON_IsArray(assets))
					return gc_fail("invalid", "plan install assets must be an array");
				if (cJSON_GetArraySize(assets) > 8)
					return gc_fail("invalid", "plan install may list at most 8 assets");
				if (cJSON_GetArraySize(assets) > 0 && schema < 2)
					return gc_fail("invalid", "plan install assets require plan schema 2");
				cJSON_ArrayForEach(a, assets) {
					const char *aname, *afile, *asha;
					const cJSON *v_mount, *v_size, *v_reuse, *v_file;
					unsigned long long asize;
					unsigned char ad[32];
					int reuse = 0;

					if (!cJSON_IsObject(a))
						return gc_fail("invalid", "each plan install asset must be an object");
					aname = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(a, "name"));
					if (!aname || !gc_asset_name_ok(aname, strlen(aname)))
						return gc_fail("invalid", "plan install asset has invalid name %s",
							       aname ? aname : "(none)");
					for (k = 0; k < nseen; k++)
						if (!strcmp(seen_names[k], aname))
							return gc_fail("invalid", "plan install lists asset %s twice", aname);
					seen_names[nseen++] = aname;
					v_mount = cJSON_GetObjectItemCaseSensitive(a, "mount");
					if (v_mount && !cJSON_IsNull(v_mount)) {
						if (!cJSON_IsString(v_mount) ||
						    !gc_asset_mount_ok(v_mount->valuestring, strlen(v_mount->valuestring)))
							return gc_fail("invalid", "plan install asset %s has an invalid mount", aname);
					}
					v_size = cJSON_GetObjectItemCaseSensitive(a, "size");
					if (number_arg(v_size, &asize))
						return gc_fail("invalid", "plan install asset %s has a bad size", aname);
					asha = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(a, "sha256"));
					if (parse_hex(asha, ad))
						return gc_fail("invalid", "plan install asset %s has a bad sha256", aname);
					v_reuse = cJSON_GetObjectItemCaseSensitive(a, "reuse");
					if (v_reuse && !cJSON_IsNull(v_reuse)) {
						if (!cJSON_IsBool(v_reuse))
							return gc_fail("invalid", "plan install asset %s: reuse must be boolean", aname);
						reuse = cJSON_IsTrue(v_reuse);
					}
					v_file = cJSON_GetObjectItemCaseSensitive(a, "file");
					afile = NULL;
					if (v_file && !cJSON_IsNull(v_file)) {
						size_t flen;

						if (!cJSON_IsString(v_file))
							return gc_fail("invalid", "plan install asset %s: bad file", aname);
						afile = v_file->valuestring;
						flen = strlen(afile);
						if (flen <= 5 || strcmp(afile + flen - 5, ".gzla"))
							return gc_fail("invalid", "plan install asset %s: file %s must end in .gzla",
								       aname, afile);
					}
					if (!reuse && !afile)
						return gc_fail("invalid", "plan install asset %s requires file unless reuse is true", aname);
					if (afile) {
						e = find(s, afile);
						if (!e || e->is_dir)
							return gc_fail("invalid", "the plan installs asset %s (%s), which is not among the files",
								       aname, afile);
						if (asize != e->size)
							return gc_fail("invalid", "the plan's size for %s differs from the file's", afile);
						if (memcmp(ad, e->sha, 32))
							return gc_fail("invalid", "the plan's sha256 for %s differs from the file's", afile);
					}
				}
			}
		} else if (!strcmp(op, "asset_add")) {
			const cJSON *ao = cJSON_GetObjectItemCaseSensitive(c, "asset");
			const cJSON *src_obj = c;
			const char *aname, *afile, *asha;
			const cJSON *v_mount, *v_size, *v_file;
			unsigned long long asize;
			unsigned char ad[32];
			size_t flen;

			if (schema < 3)
				return gc_fail("invalid", "plan asset_add requires plan schema 3");
			if (ao && !cJSON_IsNull(ao)) {
				if (!cJSON_IsObject(ao))
					return gc_fail("invalid", "plan asset_add asset must be an object");
				src_obj = ao;
			}
			aname = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(src_obj, "name"));
			if (!aname || !gc_asset_name_ok(aname, strlen(aname)))
				return gc_fail("invalid", "plan asset_add has invalid name %s",
					       aname ? aname : "(none)");
			v_mount = cJSON_GetObjectItemCaseSensitive(src_obj, "mount");
			if (v_mount && !cJSON_IsNull(v_mount)) {
				if (!cJSON_IsString(v_mount) ||
				    !gc_asset_mount_ok(v_mount->valuestring, strlen(v_mount->valuestring)))
					return gc_fail("invalid", "plan asset_add %s has an invalid mount", aname);
			}
			v_size = cJSON_GetObjectItemCaseSensitive(src_obj, "size");
			if (number_arg(v_size, &asize))
				return gc_fail("invalid", "plan asset_add %s has a bad size", aname);
			asha = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(src_obj, "sha256"));
			if (parse_hex(asha, ad))
				return gc_fail("invalid", "plan asset_add %s has a bad sha256", aname);
			v_file = cJSON_GetObjectItemCaseSensitive(src_obj, "file");
			if (!v_file && src_obj != c)
				v_file = cJSON_GetObjectItemCaseSensitive(c, "file");
			afile = cJSON_GetStringValue(v_file);
			if (!afile)
				return gc_fail("invalid", "plan asset_add %s requires file", aname);
			flen = strlen(afile);
			if (flen <= 5 || strcmp(afile + flen - 5, ".gzla"))
				return gc_fail("invalid", "plan asset_add %s: file %s must end in .gzla",
					       aname, afile);
			e = find(s, afile);
			if (!e || e->is_dir)
				return gc_fail("invalid", "the plan adds asset %s (%s), which is not among the files",
					       aname, afile);
			if (asize != e->size)
				return gc_fail("invalid", "the plan's size for %s differs from the file's", afile);
			if (memcmp(ad, e->sha, 32))
				return gc_fail("invalid", "the plan's sha256 for %s differs from the file's", afile);
		} else if (!strcmp(op, "asset_remove")) {
			const char *aname;

			if (schema < 3)
				return gc_fail("invalid", "plan asset_remove requires plan schema 3");
			aname = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(c, "name"));
			if (!aname || !gc_asset_name_ok(aname, strlen(aname)))
				return gc_fail("invalid", "plan asset_remove has invalid name %s",
					       aname ? aname : "(none)");
		} else if (!strcmp(op, "system")) {
			const char *dir = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(c, "dir"));

			e = dir ? find(s, dir) : NULL;
			if (!e || !e->is_dir)
				return gc_fail("invalid", "the plan's system update %s is not among the dirs",
					       dir ? dir : "(none)");
		}
	}
	return 0;
}

static void add_item(struct entry *e, const char *rel, const char *src,
		     int is_dir, unsigned long long size)
{
	if (e->nitems == e->cap) {
		e->cap = e->cap ? e->cap * 2 : 16;
		e->items = realloc(e->items, e->cap * sizeof(*e->items));
		if (!e->items) {
			fputs("gizlet-card: out of memory\n", stderr);
			exit(1);
		}
	}
	e->items[e->nitems].rel = gc_strdup(rel);
	e->items[e->nitems].src = gc_strdup(src);
	e->items[e->nitems].is_dir = is_dir;
	e->items[e->nitems].size = size;
	e->nitems++;
}

/* The host directory's tree, parents before children. */
static int scan_dir(struct entry *e, const char *src, const char *rel, int depth)
{
	struct host_entry *list;
	size_t n, i;
	int rc = 0;

	if (depth > 32)
		return gc_fail("invalid", "%s: nested too deeply", e->src);
	if (host_list(src, &list, &n))
		return -1;
	for (i = 0; i < n && !rc; i++) {
		char *path = host_join(src, list[i].name);
		size_t len = strlen(rel) + strlen(list[i].name) + 2;
		char *sub = gc_xmalloc(len);

		snprintf(sub, len, "%s%s%s", rel, *rel ? "/" : "", list[i].name);
		if (list[i].bad_name || !names_valid_component(list[i].name))
			rc = gc_fail("invalid", "%s: unusable name in %s", e->name, sub);
		else if (list[i].st.type == HOST_FILE)
			add_item(e, sub, path, 0, list[i].st.size);
		else if (list[i].st.type == HOST_DIR) {
			add_item(e, sub, path, 1, 0);
			rc = scan_dir(e, path, sub, depth + 1);
		} else
			rc = gc_fail("invalid", "%s: %s is not a regular file or directory",
				     e->name, sub);
		free(sub);
		free(path);
	}
	host_free_list(list, n);
	return rc;
}

static int hash_host(const char *path, unsigned char sha[32],
		     unsigned long long *size, struct stage *s, const char *label)
{
	struct host_file *f = host_open_read(path);
	struct sha256 h;
	unsigned char *buf;
	long long n;

	if (!f)
		return host_fail("opening", path);
	buf = gc_xmalloc(1u << 20);
	sha256_init(&h);
	*size = 0;
	while ((n = host_read(f, buf, 1u << 20)) > 0) {
		if (gc_check_stop()) {
			n = -1;
			break;
		}
		sha256_update(&h, buf, (size_t) n);
		*size += (unsigned long long) n;
		s->done += (uint64_t) n;
		gc_progress(s->done, s->total, label);
	}
	free(buf);
	host_close(f);
	if (n < 0)
		return -1;
	sha256_final(&h, sha);
	return 0;
}

static int verify_host(struct stage *s)
{
	size_t i, j;

	for (i = 0; i < s->n; i++) {
		struct entry *e = &s->e[i];
		struct host_stat st;
		unsigned char sha[32];
		unsigned long long size;

		if (e->existing)
			continue;
		if (host_lstat(e->src, &st))
			return host_fail("reading", e->src);
		if (e->is_dir) {
			if (st.type != HOST_DIR)
				return gc_fail("invalid", "%s is not a directory", e->src);
			continue;
		}
		if (st.type != HOST_FILE)
			return gc_fail("invalid", "%s is not a regular file", e->src);
		if (st.size != e->size)
			return gc_fail("checksum", "%s is %llu bytes, not %llu",
				       e->src, st.size, e->size);
		if (hash_host(e->src, sha, &size, s, e->name))
			return -1;
		if (size != e->size || memcmp(sha, e->sha, 32))
			return gc_fail("checksum", "the sha256 of %s does not match", e->src);
	}
	for (i = 0; i < s->n; i++) {
		struct entry *e = &s->e[i];

		if (!e->is_dir)
			continue;
		for (j = 0; j < e->nitems; j++) {
			struct item *it = &e->items[j];
			unsigned long long size;

			if (it->is_dir)
				continue;
			if (hash_host(it->src, it->sha, &size, s, e->name))
				return -1;
			if (size != it->size)
				return gc_fail("checksum", "%s changed while it was read", it->src);
		}
	}
	return 0;
}

static unsigned long long entry_bytes(const struct entry *e)
{
	unsigned long long total = 0;
	size_t j;

	if (!e->is_dir)
		return e->size;
	for (j = 0; j < e->nitems; j++)
		total += e->items[j].size;
	return total;
}

/* Is the staged directory already on the card, file for file? */
static int same_tree(struct stage *s, struct entry *e, ext2_ino_t dir)
{
	size_t j;
	unsigned long long cards = 0;

	for (j = 0; j < e->nitems; j++) {
		struct item *it = &e->items[j];
		struct ext2_inode_large inode;
		ext2_ino_t ino;
		unsigned char sha[32];
		unsigned long long size;

		if (fsx_walk_from(dir, it->rel, &ino) || fsx_read_inode(ino, &inode)) {
			gc_clear_error();
			return 0;
		}
		if (it->is_dir) {
			if (!LINUX_S_ISDIR(inode.i_mode))
				return 0;
			continue;
		}
		if (!LINUX_S_ISREG(inode.i_mode) || EXT2_I_SIZE(&inode) != it->size)
			return 0;
		if (fsx_hash(ino, sha, &size, &s->done, s->total, e->name))
			return -1;
		if (memcmp(sha, it->sha, 32))
			return 0;
	}
	/* Nothing more on the card than in the source. */
	if (fsx_count_tree(dir, &cards))
		return -1;
	return cards == e->nitems;
}

static int write_dir(struct stage *s, struct entry *e, ext2_ino_t inbox,
		     const char *part)
{
	ext2_ino_t top;
	size_t j;

	if (fsx_mkdir(inbox, part, 0700, 0, &top))
		return -1;
	for (j = 0; j < e->nitems; j++) {
		struct item *it = &e->items[j];
		char *slash = strrchr(it->rel, '/');
		ext2_ino_t parent = top, ino;
		const char *name = it->rel;
		unsigned char sha[32];

		if (slash) {
			*slash = 0;
			if (fsx_walk_from(top, it->rel, &parent)) {
				*slash = '/';
				return -1;
			}
			*slash = '/';
			name = slash + 1;
		}
		if (it->is_dir) {
			if (fsx_mkdir(parent, name, 0700, 0, &ino))
				return -1;
			continue;
		}
		if (fsx_write_from_host(parent, name, 0600, 0, 0, it->src, it->size, 0,
					sha, &s->done, s->total, e->name))
			return -1;
		if (memcmp(sha, it->sha, 32))
			return gc_fail("checksum", "%s changed while it was copied", it->src);
		s->written += it->size;
	}
	return 0;
}

static char *part_name(const char *name)
{
	size_t len = strlen(name) + 7;
	char *p = gc_xmalloc(len);

	snprintf(p, len, ".%s.part", name);
	return p;
}

static int remove_if_present(ext2_ino_t dir, const char *name)
{
	ext2_ino_t ino;

	if (ext2fs_lookup(card.fs, dir, name, strlen(name), NULL, &ino))
		return 0;
	return fsx_remove(dir, name);
}

/* A kept directory may hold only regular files and directories; adds up
 * its files' bytes. */
static int check_kept_tree(ext2_ino_t dir, const char *label,
			   unsigned long long *bytes, int depth)
{
	struct fsx_entry *e;
	size_t n, i;
	int rc = 0;

	if (depth > 32)
		return gc_fail("invalid", "device/inbox/%s: nested too deeply", label);
	if (fsx_list(dir, &e, &n))
		return -1;
	for (i = 0; i < n && !rc; i++) {
		struct ext2_inode_large inode;

		if (fsx_read_inode(e[i].ino, &inode))
			rc = -1;
		else if (LINUX_S_ISREG(inode.i_mode))
			*bytes += EXT2_I_SIZE(&inode);
		else if (LINUX_S_ISDIR(inode.i_mode))
			rc = check_kept_tree(e[i].ino, label, bytes, depth + 1);
		else
			rc = gc_fail("invalid", "device/inbox/%s holds %s, which is not a regular file or directory",
				     label, e[i].name);
	}
	fsx_free_list(e, n);
	return rc;
}

/* Reads every file of a kept directory back; there is nothing to compare
 * them with, so it only has to be readable. */
static int read_kept_tree(struct stage *s, ext2_ino_t dir, const char *label,
			  int depth)
{
	struct fsx_entry *e;
	size_t n, i;
	int rc = 0;

	if (depth > 32)
		return gc_fail("invalid", "device/inbox/%s: nested too deeply", label);
	if (fsx_list(dir, &e, &n))
		return -1;
	for (i = 0; i < n && !rc; i++) {
		struct ext2_inode_large inode;
		unsigned char sha[32];
		unsigned long long size;

		if (fsx_read_inode(e[i].ino, &inode))
			rc = -1;
		else if (LINUX_S_ISREG(inode.i_mode))
			rc = fsx_hash(e[i].ino, sha, &size, &s->done, s->total, label);
		else if (LINUX_S_ISDIR(inode.i_mode))
			rc = read_kept_tree(s, e[i].ino, label, depth + 1);
		else
			rc = gc_fail("invalid", "device/inbox/%s holds %s, which is not a regular file or directory",
				     label, e[i].name);
	}
	fsx_free_list(e, n);
	return rc;
}

/* An entry without src: what the inbox has must be there, and for a file
 * have the size given (its SHA-256 is checked once the host files are). */
static int check_existing(struct entry *e, ext2_ino_t inbox,
			  unsigned long long *bytes)
{
	struct ext2_inode_large inode;
	ext2_ino_t ino;

	if (!inbox || ext2fs_lookup(card.fs, inbox, e->name, strlen(e->name), NULL, &ino))
		return gc_fail("not_found", "device/inbox/%s does not exist", e->name);
	if (fsx_read_inode(ino, &inode))
		return -1;
	if (e->is_dir) {
		if (!LINUX_S_ISDIR(inode.i_mode))
			return gc_fail("not_found", "device/inbox/%s is not a directory", e->name);
		if (check_kept_tree(ino, e->name, &e->card_bytes, 0))
			return -1;
		*bytes += e->card_bytes;
		return 0;
	}
	if (!LINUX_S_ISREG(inode.i_mode))
		return gc_fail("checksum", "device/inbox/%s is not a regular file", e->name);
	if (EXT2_I_SIZE(&inode) != e->size)
		return gc_fail("checksum", "device/inbox/%s is %llu bytes, not %llu", e->name,
			       (unsigned long long) EXT2_I_SIZE(&inode), e->size);
	*bytes += 2 * e->size;	/* hashed now and read back at the end */
	return 0;
}

static int verify_card(struct stage *s, ext2_ino_t inbox)
{
	size_t i, j;

	for (i = 0; i < s->n; i++) {
		struct entry *e = &s->e[i];
		ext2_ino_t ino;
		unsigned char sha[32];
		unsigned long long size;

		if (fsx_lookup(inbox, e->name, &ino))
			return -1;
		if (!e->is_dir) {
			if (fsx_hash(ino, sha, &size, &s->done, s->total, e->name))
				return -1;
			if (size != e->size || memcmp(sha, e->sha, 32))
				return gc_fail("checksum", "%s does not read back correctly", e->name);
			continue;
		}
		if (e->existing) {
			if (read_kept_tree(s, ino, e->name, 0))
				return -1;
			continue;
		}
		for (j = 0; j < e->nitems; j++) {
			struct item *it = &e->items[j];
			ext2_ino_t f;

			if (it->is_dir)
				continue;
			if (fsx_walk_from(ino, it->rel, &f) ||
			    fsx_hash(f, sha, &size, &s->done, s->total, e->name))
				return -1;
			if (size != it->size || memcmp(sha, it->sha, 32))
				return gc_fail("checksum", "%s/%s does not read back correctly",
					       e->name, it->rel);
		}
	}
	return 0;
}

static int referenced(struct stage *s, const char *name)
{
	return !strcmp(name, "plan.json") || !strcmp(name, "results.json") ||
	       find(s, name) != NULL;
}

static void free_stage(struct stage *s)
{
	size_t i, j;

	for (i = 0; i < s->n; i++) {
		for (j = 0; j < s->e[i].nitems; j++) {
			free(s->e[i].items[j].rel);
			free(s->e[i].items[j].src);
		}
		free(s->e[i].items);
	}
	free(s->e);
}

static int run(const cJSON *args, struct stage *s, cJSON **result)
{
	const cJSON *plan;
	ext2_ino_t device, inbox = 0;
	struct ext2_inode_large inode;
	unsigned long long host_bytes = 0, card_bytes = 0, copy_bytes = 0;
	unsigned long long existing_bytes = 0, kept_back = 0;
	unsigned long long needed_blocks = 0;
	long long needed, free_bytes;
	size_t i;
	char *text = NULL;
	struct fsx_entry *list;
	size_t nlist;
	int rc;

	if (parse_args(args, s, &plan) || check_plan(s, plan))
		return -1;
	if (card_open() || card_can_write())
		return -1;
	if (fsx_walk("device", &device) || fsx_read_inode(device, &inode))
		return -1;
	if (!LINUX_S_ISDIR(inode.i_mode))
		return gc_fail("invalid", "device is not a directory");
	if (!ext2fs_lookup(card.fs, device, "inbox", 5, NULL, &inbox)) {
		if (fsx_read_inode(inbox, &inode))
			return -1;
		if (!LINUX_S_ISDIR(inode.i_mode))
			return gc_fail("invalid", "device/inbox is not a directory");
	} else {
		inbox = 0;
	}

	for (i = 0; i < s->n; i++) {
		struct entry *e = &s->e[i];
		ext2_ino_t ino;

		if (e->existing) {
			if (check_existing(e, inbox, &existing_bytes))
				return -1;
			kept_back += e->is_dir ? e->card_bytes : e->size;
			continue;
		}
		if (e->is_dir && scan_dir(e, e->src, "", 0))
			return -1;
		host_bytes += entry_bytes(e);
		if (inbox && !ext2fs_lookup(card.fs, inbox, e->name, strlen(e->name), NULL, &ino) &&
		    !fsx_read_inode(ino, &inode)) {
			if (!e->is_dir && LINUX_S_ISREG(inode.i_mode) &&
			    EXT2_I_SIZE(&inode) == e->size)
				e->on_card = 1;
			if (e->is_dir && LINUX_S_ISDIR(inode.i_mode))
				e->on_card = 1;
		}
		gc_clear_error();
		if (e->on_card)
			card_bytes += entry_bytes(e);
	}
	s->total = host_bytes * 3 + card_bytes + existing_bytes;
	if (verify_host(s))
		return -1;

	for (i = 0; i < s->n; i++) {
		struct entry *e = &s->e[i];
		ext2_ino_t ino;
		unsigned char sha[32];
		unsigned long long size;

		if (e->existing) {
			if (!e->is_dir) {
				if (fsx_lookup(inbox, e->name, &ino) ||
				    fsx_hash(ino, sha, &size, &s->done, s->total, e->name))
					return -1;
				if (size != e->size || memcmp(sha, e->sha, 32))
					return gc_fail("checksum", "the sha256 of device/inbox/%s does not match",
						       e->name);
			}
			e->keep = 1;
			continue;
		}
		if (!e->on_card || fsx_lookup(inbox, e->name, &ino))
			continue;
		if (e->is_dir) {
			rc = same_tree(s, e, ino);
			if (rc < 0)
				return -1;
			e->keep = rc;
		} else {
			if (fsx_hash(ino, sha, &size, &s->done, s->total, e->name))
				return -1;
			e->keep = size == e->size && !memcmp(sha, e->sha, 32);
		}
	}
	gc_clear_error();
	for (i = 0; i < s->n; i++) {
		struct entry *e = &s->e[i];
		size_t j;

		if (e->keep)
			continue;
		copy_bytes += entry_bytes(e);
		if (!e->is_dir) {
			needed_blocks += fsx_blocks_for(e->size);
			continue;
		}
		needed_blocks += 1;
		for (j = 0; j < e->nitems; j++)
			needed_blocks += e->items[j].is_dir ? 1 : fsx_blocks_for(e->items[j].size);
	}
	if (plan) {
		text = cJSON_PrintUnformatted(plan);
		if (!text)
			return gc_fail("invalid", "plan cannot be written");
		needed_blocks += fsx_blocks_for(strlen(text) + 1);
	}
	if (!inbox)
		needed_blocks += 1;
	needed = (long long) needed_blocks * card.fs->blocksize;
	free_bytes = card_free_bytes();
	if (needed > free_bytes) {
		free(text);
		return gc_fail_space(needed, free_bytes);
	}
	s->total = s->done + copy_bytes + host_bytes + kept_back;

	if (card_begin_write())
		goto fail;
	if (!inbox && fsx_mkdir(device, "inbox", 0700, 0, &inbox))
		goto fail;
	for (i = 0; i < s->n; i++) {
		struct entry *e = &s->e[i];
		char *part;
		unsigned char sha[32];

		if (e->keep)
			continue;
		part = part_name(e->name);
		rc = remove_if_present(inbox, part);
		if (!rc && e->is_dir) {
			rc = write_dir(s, e, inbox, part);
		} else if (!rc) {
			rc = fsx_write_from_host(inbox, part, 0600, 0, 0, e->src, e->size, 0,
						 sha, &s->done, s->total, e->name);
			if (!rc && memcmp(sha, e->sha, 32))
				rc = gc_fail("checksum", "%s changed while it was copied", e->src);
			if (!rc)
				s->written += e->size;
		}
		if (!rc)
			rc = fsx_rename(inbox, part, e->name);
		if (rc) {
			struct gc_error saved = gc_err;

			gc_clear_error();
			remove_if_present(inbox, part);
			gc_err = saved;
		}
		free(part);
		if (rc)
			goto fail;
	}
	if (remove_if_present(inbox, "plan.json.new"))
		goto fail;
	if (plan) {
		size_t len = strlen(text);

		text[len] = '\n';
		if (fsx_write_buffer(inbox, "plan.json.new", 0600, text, len + 1) ||
		    fsx_rename(inbox, "plan.json.new", "plan.json"))
			goto fail;
	} else if (remove_if_present(inbox, "plan.json")) {
		goto fail;
	}
	if (fsx_list(inbox, &list, &nlist))
		goto fail;
	rc = 0;
	for (i = 0; i < nlist && !rc; i++)
		if (!referenced(s, list[i].name))
			rc = fsx_remove(inbox, list[i].name);
	fsx_free_list(list, nlist);
	if (rc || fsx_touch(inbox) || card_flush())
		goto fail;
	if (verify_card(s, inbox))
		goto fail;
	free(text);
	*result = cJSON_CreateObject();
	cJSON_AddItemToObject(*result, "written", gc_num((long long) s->written));
	cJSON_AddBoolToObject(*result, "verified", 1);
	return 0;
fail:
	free(text);
	if (card.cleared_valid) {
		struct gc_error saved = gc_err;

		gc_clear_error();
		card_flush();
		gc_err = saved;
	}
	return -1;
}

int op_stage(const cJSON *args, cJSON **result)
{
	struct stage s;
	int rc;

	memset(&s, 0, sizeof(s));
	rc = run(args, &s, result);
	free_stage(&s);
	return rc;
}
