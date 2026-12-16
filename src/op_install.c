/*
 * gizlet-card: install and uninstall, as the handheld's own installer does
 * them (gizlet/os v0.7.2: launcher/src/apps.rs, store.rs, inbox.rs, lib.rs).
 *
 * An install unpacks the package into
 * device/packages/{apps,runtimes}/.install-gizlet-card, renames the installed
 * version to .old-<id>, the new one to <id>, and deletes .old-<id>; before
 * that, device/store/pending.json records the origin the package takes once its
 * new version is in place, and origins.json (or runtimes/<id>/origin.json) is
 * written and pending.json deleted after. These are the launcher's names and
 * order, so a write cut short is finished by the handheld's own recovery
 * (Library::recover for apps/ and runtimes/, Store::recover for pending.json)
 * once e2fsck -p has repaired the card. To keep every intermediate state one
 * e2fsck -p repairs, a directory is renamed in one block write (dirblk.c) and
 * files are replaced as fsx_write_atomic replaces them. Every check runs
 * before the first write.
 *
 * Copyright (C) 2026 Gizlet contributors. GPL-2.0; see LICENSE.
 */
#include "gc.h"

#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

#define FS (card.fs)
#define MANIFEST "manifest.json"
#define ASSET_META "asset.json"
#define CHECKSUMS "CHECKSUMS"
#define STAGING ".install-gizlet-card"
#define TRASH_SUFFIX "-gizlet-card"
#define MAX_TOTAL_BYTES (8ULL << 30)
#define MAX_SPLIT_TOTAL_BYTES (4ULL << 30)
#define MAX_COMBINED_ENTRIES 20000
#define MAX_ASSETS 8
#define MAX_MANIFEST_BYTES (64ULL << 10)
#define MAX_CHECKSUMS_BYTES (4ULL << 20)
#define MAX_SMALL (16u << 20)
#define DEFAULT_TARGET "aarch64-unknown-linux-gnu"
#define DEFAULT_TIER "lite"

/* ---- names ---- */

/* apps.rs is_valid_id */
static int app_id_ok(const char *s, size_t len)
{
	size_t i, part = 0, parts = 1;

	if (len > 128)
		return 0;
	for (i = 0; i < len; i++) {
		unsigned char c = (unsigned char) s[i];

		if (c == '.') {
			if (!part)
				return 0;
			part = 0;
			parts++;
		} else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
			   c == '_') {
			part++;
		} else {
			return 0;
		}
	}
	return part && parts >= 2;
}

static int hex_lower(const char *s, size_t len, size_t want)
{
	size_t i;

	if (len != want)
		return 0;
	for (i = 0; i < len; i++)
		if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f')))
			return 0;
	return 1;
}

/* store.rs is_repo: github.com/<owner>/<repo> or gizlet.io/<owner>/<slug>. */
static int repo_ok(const char *r)
{
	if (!strncmp(r, "github.com/", 11)) {
		const char *p = r + 11, *slash = strchr(p, '/');
		const char *parts[2];
		size_t lens[2], k, i;

		if (!slash || strchr(slash + 1, '/'))
			return 0;
		parts[0] = p;
		lens[0] = (size_t) (slash - p);
		parts[1] = slash + 1;
		lens[1] = strlen(parts[1]);
		for (k = 0; k < 2; k++) {
			if (!lens[k] || (lens[k] == 1 && parts[k][0] == '.') ||
			    (lens[k] == 2 && parts[k][0] == '.' && parts[k][1] == '.'))
				return 0;
			for (i = 0; i < lens[k]; i++) {
				unsigned char c = (unsigned char) parts[k][i];

				if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
				      (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-'))
					return 0;
			}
		}
		return 1;
	}
	if (!strncmp(r, "gizlet.io/", 10)) {
		const char *owner = r + 10, *slash = strchr(owner, '/'), *slug;
		size_t olen, slen, i;

		if (!slash || strchr(slash + 1, '/'))
			return 0;
		olen = (size_t) (slash - owner);
		slug = slash + 1;
		slen = strlen(slug);
		if (olen < 1 || olen > 39 || owner[0] == '-' || owner[olen - 1] == '-')
			return 0;
		for (i = 0; i < olen; i++) {
			unsigned char c = (unsigned char) owner[i];

			if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'))
				return 0;
			if (c == '-' && i + 1 < olen && owner[i + 1] == '-')
				return 0;
		}
		if (slen < 1 || slen > 100 || (slen == 1 && slug[0] == '.') ||
		    (slen == 2 && slug[0] == '.' && slug[1] == '.'))
			return 0;
		for (i = 0; i < slen; i++) {
			unsigned char c = (unsigned char) slug[i];

			if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
			      c == '.' || c == '_' || c == '-'))
				return 0;
		}
		return 1;
	}
	return 0;
}

/* apps.rs runs_here */
static int runs_here(const char *target, size_t tlen, const char *device)
{
	size_t a = 0, b = 0, sfx = strlen("-unknown-linux-musl");

	if (tlen == strlen(device) && !memcmp(target, device, tlen))
		return 1;
	if (!strstr(device, "-linux-") || tlen < sfx ||
	    memcmp(target + tlen - sfx, "-unknown-linux-musl", sfx))
		return 0;
	while (a < tlen && target[a] != '-')
		a++;
	while (device[b] && device[b] != '-')
		b++;
	return a == b && !memcmp(target, device, a);
}

static int jv_eq(const struct jv *v, const char *s)
{
	return v && v->type == JV_STR && v->len == strlen(s) && !memcmp(v->str, s, v->len);
}

static char *concat3(const char *a, const char *b, const char *c)
{
	size_t la = strlen(a), lb = strlen(b), lc = strlen(c);
	char *s = gc_xmalloc(la + lb + lc + 1);

	memcpy(s, a, la);
	memcpy(s + la, b, lb);
	memcpy(s + la + lb, c, lc + 1);
	return s;
}

static char *mount_join(const char *mount, const char *rel)
{
	if (!mount || !*mount)
		return gc_strdup(rel);
	return concat3(mount, "/", rel);
}

static char *ascii_lower_str(const char *s)
{
	char *out = gc_strdup(s), *p;

	for (p = out; *p; p++)
		if (*p >= 'A' && *p <= 'Z')
			*p += 32;
	return out;
}

static int paths_overlap_ci(const char *a, const char *b)
{
	char *la, *lb;
	size_t na, nb;
	int hit = 0;

	if (!a || !*a || !b || !*b)
		return 1;
	la = rust_lowercase(a);
	lb = rust_lowercase(b);
	na = strlen(la);
	nb = strlen(lb);
	if (na == nb && !memcmp(la, lb, na))
		hit = 1;
	else if (na < nb && !memcmp(la, lb, na) && lb[na] == '/')
		hit = 1;
	else if (nb < na && !memcmp(la, lb, nb) && la[nb] == '/')
		hit = 1;
	free(la);
	free(lb);
	return hit;
}

/* Returns 1 if `path` equals `base` or lies strictly under `base/` (case-insensitive). */
static int path_eq_or_under_ci(const char *path, const char *base)
{
	char *lp, *lb;
	size_t np, nb;
	int hit = 0;

	if (!base || !*base)
		return 1;
	if (!path || !*path)
		return 0;
	lp = rust_lowercase(path);
	lb = rust_lowercase(base);
	np = strlen(lp);
	nb = strlen(lb);
	if (np == nb && !memcmp(lp, lb, np))
		hit = 1;
	else if (np > nb && !memcmp(lp, lb, nb) && lp[nb] == '/')
		hit = 1;
	free(lp);
	free(lb);
	return hit;
}

static int is_gizlet_path(const char *path)
{
	const char *slash = strchr(path, '/');
	size_t n = slash ? (size_t) (slash - path) : strlen(path);

	return n == 7 &&
	       path[0] == '.' &&
	       (path[1] == 'g' || path[1] == 'G') &&
	       (path[2] == 'i' || path[2] == 'I') &&
	       (path[3] == 'z' || path[3] == 'Z') &&
	       (path[4] == 'l' || path[4] == 'L') &&
	       (path[5] == 'e' || path[5] == 'E') &&
	       (path[6] == 't' || path[6] == 'T');
}

static int has_manifest_basename(const char *path)
{
	const char *slash = strrchr(path, '/');
	const char *base = slash ? slash + 1 : path;

	return rust_eq_ignore_ascii_case(base, MANIFEST);
}

static int parse_hex64(const char *sha, char lower[65], unsigned char digest[32])
{
	int i;

	if (!sha || strlen(sha) != 64)
		return -1;
	for (i = 0; i < 64; i++)
		lower[i] = sha[i] >= 'A' && sha[i] <= 'F' ? (char) (sha[i] + 32) : sha[i];
	lower[64] = 0;
	if (!hex_lower(lower, 64, 64))
		return -1;
	for (i = 0; i < 32; i++) {
		unsigned hi = lower[2 * i] <= '9' ? lower[2 * i] - '0' : lower[2 * i] - 'a' + 10;
		unsigned lo = lower[2 * i + 1] <= '9' ? lower[2 * i + 1] - '0' : lower[2 * i + 1] - 'a' + 10;

		digest[i] = (unsigned char) (hi << 4 | lo);
	}
	return 0;
}

struct pathset {
	char **slot;
	size_t cap, n;
};

static unsigned long pathset_hash(const char *s)
{
	unsigned long h = 2166136261u;

	while (*s)
		h = (h ^ (unsigned char) *s++) * 16777619u;
	return h;
}

/* Takes ownership of k. Returns 1 if inserted, 0 if already present. */
static int pathset_insert(struct pathset *s, char *k)
{
	size_t i;

	if ((s->n + 1) * 2 > s->cap) {
		struct pathset b = { NULL, s->cap ? s->cap * 2 : 64, 0 };

		b.slot = calloc(b.cap, sizeof(char *));
		if (!b.slot) {
			fputs("gizlet-card: out of memory\n", stderr);
			exit(1);
		}
		for (i = 0; i < s->cap; i++)
			if (s->slot[i])
				pathset_insert(&b, s->slot[i]);
		free(s->slot);
		*s = b;
	}
	for (i = pathset_hash(k) % s->cap; s->slot[i]; i = (i + 1) % s->cap)
		if (!strcmp(s->slot[i], k)) {
			free(k);
			return 0;
		}
	s->slot[i] = k;
	s->n++;
	return 1;
}

static int pathset_has(const struct pathset *s, const char *k)
{
	size_t i;

	if (!s->cap)
		return 0;
	for (i = pathset_hash(k) % s->cap; s->slot[i]; i = (i + 1) % s->cap)
		if (!strcmp(s->slot[i], k))
			return 1;
	return 0;
}

static void pathset_free(struct pathset *s)
{
	size_t i;

	for (i = 0; i < s->cap; i++)
		free(s->slot[i]);
	free(s->slot);
	memset(s, 0, sizeof(*s));
}

/* str::lines: the next line, without its \n or \r\n. */
static int next_line(const char *t, size_t len, size_t *pos, const char **line, size_t *n)
{
	const char *nl;

	if (*pos >= len)
		return 0;
	*line = t + *pos;
	nl = memchr(*line, '\n', len - *pos);
	if (!nl) {
		*n = len - *pos;
		*pos = len;
		return 1;
	}
	*n = (size_t) (nl - *line);
	*pos = (size_t) (nl - t) + 1;
	if (*n && (*line)[*n - 1] == '\r')
		(*n)--;
	return 1;
}

/* u64::from_str: an optional +, then decimal digits, no overflow. */
static int u64_parse(const char *s, size_t len, unsigned long long *out)
{
	unsigned long long v = 0;
	size_t i = 0;

	if (len && s[0] == '+')
		i = 1;
	if (i == len)
		return -1;
	for (; i < len; i++) {
		unsigned d = (unsigned char) s[i] - '0';

		if (d > 9 || v > (~0ULL - d) / 10)
			return -1;
		v = v * 10 + d;
	}
	*out = v;
	return 0;
}

static unsigned long current_pid(void)
{
#ifdef _WIN32
	return (unsigned long) GetCurrentProcessId();
#else
	return (unsigned long) getpid();
#endif
}

/* The temporary name write_atomic uses for name. */
static size_t tmp_len(const char *name)
{
	const char *dot = strrchr(name, '.');
	size_t stem = dot && dot != name ? (size_t) (dot - name) : strlen(name);
	char pid[24];

	return stem + (size_t) snprintf(pid, sizeof(pid), ".%lu.tmp", current_pid());
}

/* ---- the card ---- */

/* name in dir: 0 found, 1 missing, -1 an error. */
static int look(ext2_ino_t dir, const char *name, ext2_ino_t *ino,
		struct ext2_inode_large *inode)
{
	errcode_t err;

	if (!dir)
		return 1;
	err = ext2fs_lookup(FS, dir, name, strlen(name), NULL, ino);
	if (err == EXT2_ET_FILE_NOT_FOUND)
		return 1;
	if (err)
		return gc_fail_ext2(err, "looking up %s", name);
	return inode && fsx_read_inode(*ino, inode) ? -1 : 0;
}

/* The subdirectory name of dir, or 0 when it is missing or not one. */
static int subdir(ext2_ino_t dir, const char *name, ext2_ino_t *out)
{
	struct ext2_inode_large inode;
	ext2_ino_t ino;
	int rc = look(dir, name, &ino, &inode);

	*out = 0;
	if (rc < 0)
		return -1;
	if (!rc && LINUX_S_ISDIR(inode.i_mode))
		*out = ino;
	return 0;
}

/* fs::read (or read_to_string, utf8) of a regular file: 0, or 1 when it
 * is missing, not a regular file, larger than max or not UTF-8. */
static int read_text(ext2_ino_t dir, const char *name, size_t max, int utf8, char **data,
		     size_t *len)
{
	struct ext2_inode_large inode;
	ext2_ino_t ino;
	int rc = look(dir, name, &ino, &inode);

	if (rc)
		return rc;
	if (!LINUX_S_ISREG(inode.i_mode) || EXT2_I_SIZE(&inode) > max)
		return 1;
	if (fsx_read_small(ino, max, data, len))
		return -1;
	if (utf8 && !rust_utf8_ok(*data, *len)) {
		free(*data);
		*data = NULL;
		return 1;
	}
	return 0;
}

/* Room in the block that holds name, compacted; 0 when there is no name. */
static int room_beside(ext2_ino_t dir, const char *name, unsigned *room)
{
	blk64_t pblk;
	ext2_ino_t ino;
	int rc = look(dir, name, &ino, NULL);

	*room = 0;
	if (rc)
		return rc < 0 ? -1 : 0;
	return dirblk_find(dir, name, &pblk, room);
}

/* ---- manifest.json: Manifest::parse ---- */

struct manifest_asset {
	const struct jv *name;
	const struct jv *mount;		/* NULL when omitted/null -> "" */
	int is_file;			/* 0: "dir" (default), 1: "file" */
	int download;			/* 1: true (default), 0: false */
	int required;			/* 1: true (default), 0: false */
	int has_detect;			/* 1 when detect is a non-empty array */
	unsigned long long size;	/* 0 when download == 0 */
	const struct jv *sha256;	/* NULL when download == 0 */
};

struct manifest {
	struct jv *root;
	unsigned long long schema;
	const struct jv *id, *name, *version, *tier, *target, *entry;
	const struct jv *rootfs, *payload, *runner, *runtimes, *settings;
	struct manifest_asset assets[MAX_ASSETS];
	size_t nassets;
	int service, runtime;
};

static void manifest_free(struct manifest *m)
{
	json_free(m->root);
	memset(m, 0, sizeof(*m));
}

enum {
	M_SCHEMA, M_KIND, M_RUNTIME, M_ID, M_NAME, M_CATEGORY, M_VERSION, M_TIER,
	M_TARGET, M_ENTRY, M_SETTINGS, M_ICON, M_COLOR, M_DESCRIPTION, M_NAMES,
	M_DESCRIPTIONS, M_MEMORY_TIER, M_ROOTFS, M_CAPABILITIES, M_RUNNER,
	M_RUNTIMES, M_ARGS, M_PAYLOAD, M_MOUNT_NAMES, M_PLATFORM, M_ASSETS, M_COUNT
};

static const char *const m_field[M_COUNT] = {
	"schema", "kind", "runtime", "id", "name", "category", "version", "tier",
	"target", "entry", "settings", "icon", "color", "description", "names",
	"descriptions", "memory_tier", "rootfs", "capabilities", "runner",
	"runtimes", "args", "payload", "mount_names", "platform", "assets",
};

/* Option<u32> */
static int opt_u32(const struct jv *v)
{
	return v->type == JV_NULL ||
	       (v->type == JV_NUM && v->numkind == JN_U64 && v->u <= 0xffffffffULL);
}

/* Option<String> */
static int opt_string(const struct jv *v)
{
	return v->type == JV_NULL || json_is_string(v);
}

/* BTreeMap<String, String> */
static int string_map(const struct jv *v)
{
	size_t i;

	if (v->type != JV_OBJ)
		return 0;
	for (i = 0; i < v->n; i++)
		if (!json_is_string(v->keys[i]) || !json_is_string(v->items[i]))
			return 0;
	return 1;
}

/* Vec<String> */
static int string_array(const struct jv *v)
{
	size_t i;

	if (v->type != JV_ARR)
		return 0;
	for (i = 0; i < v->n; i++)
		if (!json_is_string(v->items[i]))
			return 0;
	return 1;
}

static int blank(const struct jv *v)
{
	size_t n;

	rust_trim(v->str, v->len, &n);
	return n == 0;
}

/* name_problem of a string that may hold NUL. */
static const char *path_problem(const struct jv *v)
{
	if (memchr(v->str, 0, v->len))
		return "is not a relative path";
	return zip_name_problem(v->str);
}

static const char *single_filename_problem(const struct jv *v)
{
	const char *problem = path_problem(v);

	if (problem)
		return problem;
	if (strchr(v->str, '/'))
		return "must be a single filename";
	return NULL;
}

static const char *dep_problem(const struct jv *v)
{
	const char *p, *slash;

	if (memchr(v->str, 0, v->len))
		return "is not a valid runtime reference";
	if (blank(v))
		return "is empty";
	if (app_id_ok(v->str, v->len) || repo_ok(v->str))
		return NULL;
	if (v->str[0] == '/' || strpbrk(v->str, "\\?#"))
		return "is not a valid runtime reference";
	for (p = v->str; ; p = slash + 1) {
		size_t plen;

		slash = strchr(p, '/');
		plen = slash ? (size_t) (slash - p) : strlen(p);
		if (!plen || (plen == 1 && p[0] == '.') ||
		    (plen == 2 && p[0] == '.' && p[1] == '.'))
			return "has an empty, . or .. part";
		if (!slash)
			break;
	}
	return NULL;
}

/* Manifest::parse (with validate): 0, or -1 with why. */
static int parse_manifest(const char *text, size_t len, struct manifest *m, char *why,
			  size_t whylen)
{
	static const char *const caps[3] = {
		"CAP_NET_ADMIN", "CAP_NET_BIND_SERVICE", "CAP_NET_RAW",
	};
	const struct jv *f[M_COUNT];
	const struct jv *kind;
	unsigned long long schema = 1;
	struct jv *root;
	size_t i, j, dashes = 0;
	int k, is_service, is_runtime, has_runner;

	memset(m, 0, sizeof(*m));
	memset(f, 0, sizeof(f));
	root = json_parse(text, len, why, whylen);
	if (!root)
		return -1;
	if (root->type != JV_OBJ) {
		snprintf(why, whylen, "manifest.json must be a JSON object");
		goto bad;
	}
	for (i = 0; i < root->n; i++) {
		const struct jv *key = root->keys[i], *v = root->items[i];
		int ok;

		if (!json_is_string(key)) {
			snprintf(why, whylen, "manifest.json: a key is not valid Unicode");
			goto bad;
		}
		for (k = 0; k < M_COUNT; k++)
			if (json_key_is(key, m_field[k]))
				break;
		if (k == M_COUNT)
			continue;	/* unknown fields are ignored */
		if (f[k]) {
			snprintf(why, whylen, "manifest.json: duplicate field `%s`", m_field[k]);
			goto bad;
		}
		f[k] = v;
		switch (k) {
		case M_SCHEMA:
		case M_RUNTIME:
			ok = opt_u32(v);
			break;
		case M_ID:
		case M_NAME:
		case M_VERSION:
		case M_TIER:
		case M_TARGET:
			ok = json_is_string(v);
			break;
		case M_NAMES:
		case M_DESCRIPTIONS:
			ok = string_map(v);
			break;
		case M_CAPABILITIES:
		case M_RUNTIMES:
		case M_ARGS:
		case M_MOUNT_NAMES:
			ok = string_array(v);
			break;
		case M_ASSETS:
			ok = v->type == JV_NULL || v->type == JV_ARR;
			break;
		default:
			ok = opt_string(v);
		}
		if (!ok) {
			snprintf(why, whylen, "manifest.json: invalid type for `%s`", m_field[k]);
			goto bad;
		}
	}
	for (k = M_ID; k <= M_TARGET; k++)
		if (k != M_CATEGORY && !f[k]) {
			snprintf(why, whylen, "manifest.json: missing field `%s`", m_field[k]);
			goto bad;
		}
	/* validate */
	if (f[M_SCHEMA] && f[M_SCHEMA]->type == JV_NUM)
		schema = f[M_SCHEMA]->u;
	kind = f[M_KIND] && f[M_KIND]->type == JV_STR ? f[M_KIND] : NULL;
	if (!((schema == 1 && (!kind || jv_eq(kind, "app"))) ||
	      (schema == 2 && kind && (jv_eq(kind, "app") || jv_eq(kind, "service"))) ||
	      (schema == 3 && kind && (jv_eq(kind, "app") || jv_eq(kind, "service") ||
				       jv_eq(kind, "runtime"))) ||
	      ((schema == 4 || schema == 5) && kind &&
	       (jv_eq(kind, "app") || jv_eq(kind, "service"))))) {
		snprintf(why, whylen, "unsupported manifest schema or kind");
		goto bad;
	}
	is_service = kind && jv_eq(kind, "service");
	is_runtime = kind && jv_eq(kind, "runtime");
	if (schema < 4 && f[M_ASSETS]) {
		snprintf(why, whylen, "manifest.json: assets requires schema 4 or 5");
		goto bad;
	}
	if (schema == 4 || schema == 5) {
		if (!f[M_ASSETS] || f[M_ASSETS]->type != JV_ARR || f[M_ASSETS]->n == 0) {
			snprintf(why, whylen, "manifest.json: schema %llu requires non-empty assets", schema);
			goto bad;
		}
		if (f[M_ASSETS]->n > MAX_ASSETS) {
			snprintf(why, whylen, "manifest.json: at most %d assets allowed", MAX_ASSETS);
			goto bad;
		}
		for (i = 0; i < f[M_ASSETS]->n; i++) {
			const struct jv *ao = f[M_ASSETS]->items[i];
			const struct jv *af[10] = { NULL };
			static const char *const afields[10] = {
				"name", "mount", "size", "sha256", "kind",
				"download", "required", "title", "titles", "detect",
			};
			int nfields = schema == 5 ? 10 : 4;
			int is_file = 0, download = 1, required = 1, has_detect = 0;
			size_t ai;

			if (ao->type != JV_OBJ) {
				snprintf(why, whylen, "manifest.json: assets[%lu] must be an object",
					 (unsigned long) i);
				goto bad;
			}
			for (ai = 0; ai < ao->n; ai++) {
				const struct jv *akey = ao->keys[ai], *aval = ao->items[ai];
				int ak, aok;

				if (!json_is_string(akey)) {
					snprintf(why, whylen, "manifest.json: invalid key in assets[%lu]",
						 (unsigned long) i);
					goto bad;
				}
				for (ak = 0; ak < nfields; ak++)
					if (json_key_is(akey, afields[ak]))
						break;
				if (ak == nfields)
					continue;
				if (af[ak]) {
					snprintf(why, whylen, "manifest.json: duplicate `%s` in assets[%lu]",
						 afields[ak], (unsigned long) i);
					goto bad;
				}
				af[ak] = aval;
				switch (ak) {
				case 0: /* name */
					aok = json_is_string(aval);
					break;
				case 1: /* mount */
				case 4: /* kind */
				case 7: /* title */
					aok = opt_string(aval);
					break;
				case 2: /* size */
					aok = (schema == 5 && aval->type == JV_NULL) ||
					      (aval->type == JV_NUM && aval->numkind == JN_U64);
					break;
				case 3: /* sha256 */
					aok = schema == 5 ? opt_string(aval) : json_is_string(aval);
					break;
				case 5: /* download */
				case 6: /* required */
					aok = aval->type == JV_NULL || aval->type == JV_BOOL;
					break;
				case 8: /* titles */
					aok = aval->type == JV_NULL || string_map(aval);
					break;
				default: /* 9: detect */
					aok = aval->type == JV_NULL || aval->type == JV_ARR;
					if (aok && aval->type == JV_ARR) {
						size_t di;

						if (aval->n > 4)
							aok = 0;
						for (di = 0; aok && di < aval->n; di++)
							if (aval->items[di]->type != JV_OBJ ||
							    !json_valid_value(aval->items[di]))
								aok = 0;
					}
				}
				if (!aok) {
					snprintf(why, whylen, "manifest.json: invalid `%s` in assets[%lu]",
						 afields[ak], (unsigned long) i);
					goto bad;
				}
			}
			if (!af[0]) {
				snprintf(why, whylen, "manifest.json: assets[%lu] missing required field",
					 (unsigned long) i);
				goto bad;
			}
			if (!gc_asset_name_ok(af[0]->str, af[0]->len)) {
				snprintf(why, whylen, "manifest.json: invalid asset name `%s`", af[0]->str);
				goto bad;
			}
			for (j = 0; j < i; j++) {
				if (jv_eq(m->assets[j].name, af[0]->str)) {
					snprintf(why, whylen, "manifest.json: duplicate asset name `%s`",
						 af[0]->str);
					goto bad;
				}
			}
			if (af[1] && af[1]->type == JV_STR &&
			    !gc_asset_mount_ok(af[1]->str, af[1]->len)) {
				snprintf(why, whylen, "manifest.json: invalid asset mount `%s`", af[1]->str);
				goto bad;
			}
			if (schema == 5) {
				if (af[4] && af[4]->type == JV_STR) {
					if (jv_eq(af[4], "file"))
						is_file = 1;
					else if (!jv_eq(af[4], "dir")) {
						snprintf(why, whylen, "manifest.json: invalid asset kind `%s`",
							 af[4]->str);
						goto bad;
					}
				}
				if (af[5] && af[5]->type == JV_BOOL)
					download = af[5]->boolean;
				if (af[6] && af[6]->type == JV_BOOL)
					required = af[6]->boolean;
				if (af[9] && af[9]->type == JV_ARR && af[9]->n > 0)
					has_detect = 1;
				if (is_file && !(af[1] && af[1]->type == JV_STR && af[1]->len > 0)) {
					snprintf(why, whylen,
						 "manifest.json: file asset `%s` requires non-empty mount",
						 af[0]->str);
					goto bad;
				}
				if (is_file && download) {
					snprintf(why, whylen,
						 "manifest.json: file asset `%s` requires download = false",
						 af[0]->str);
					goto bad;
				}
			}
			if (download) {
				if (!af[2] || af[2]->type != JV_NUM || !af[3] || af[3]->type != JV_STR) {
					snprintf(why, whylen,
						 "manifest.json: downloadable asset `%s` requires size and sha256",
						 af[0]->str);
					goto bad;
				}
				if (schema == 5 && (af[2]->u == 0 || af[2]->u > (2ULL << 30))) {
					snprintf(why, whylen, "manifest.json: invalid asset size %llu for `%s`",
						 af[2]->u, af[0]->str);
					goto bad;
				}
				if (!hex_lower(af[3]->str, af[3]->len, 64)) {
					snprintf(why, whylen, "manifest.json: invalid asset sha256 for `%s`",
						 af[0]->str);
					goto bad;
				}
			} else {
				if ((af[2] && af[2]->type != JV_NULL) ||
				    (af[3] && af[3]->type != JV_NULL)) {
					snprintf(why, whylen,
						 "manifest.json: non-downloadable asset `%s` must not declare size or sha256",
						 af[0]->str);
					goto bad;
				}
			}
			m->assets[i].name = af[0];
			m->assets[i].mount = (af[1] && af[1]->type == JV_STR && af[1]->len > 0) ?
					     af[1] : NULL;
			m->assets[i].is_file = is_file;
			m->assets[i].download = download;
			m->assets[i].required = required;
			m->assets[i].has_detect = has_detect;
			m->assets[i].size = download ? af[2]->u : 0;
			m->assets[i].sha256 = download ? af[3] : NULL;
		}
		m->nassets = f[M_ASSETS]->n;
		if (schema == 5) {
			/* Locally mountable slots (download=false or declaring detect) must not
			 * share equal or ancestor/descendant mount paths. */
			for (i = 0; i < m->nassets; i++) {
				int loc_i = !m->assets[i].download || m->assets[i].has_detect;
				const char *mi = m->assets[i].mount ? m->assets[i].mount->str : "";

				if (!loc_i)
					continue;
				for (j = i + 1; j < m->nassets; j++) {
					int loc_j = !m->assets[j].download || m->assets[j].has_detect;
					const char *mj = m->assets[j].mount ? m->assets[j].mount->str : "";

					if (!loc_j)
						continue;
					if (paths_overlap_ci(mi, mj)) {
						snprintf(why, whylen,
							 "manifest.json: locally mountable assets `%s` and `%s` have overlapping mounts",
							 m->assets[i].name->str, m->assets[j].name->str);
						goto bad;
					}
				}
			}
		}
	}
	if (f[M_RUNTIME] && f[M_RUNTIME]->type == JV_NUM && f[M_RUNTIME]->u != 1) {
		snprintf(why, whylen, "unsupported Gizlet runtime %llu", f[M_RUNTIME]->u);
		goto bad;
	}
	if (blank(f[M_NAME]) || blank(f[M_VERSION])) {
		snprintf(why, whylen, "manifest has no %s", blank(f[M_NAME]) ? "name" : "version");
		goto bad;
	}
	if (!app_id_ok(f[M_ID]->str, f[M_ID]->len)) {
		snprintf(why, whylen, "id must be reverse-DNS");
		goto bad;
	}
	if (!jv_eq(f[M_TIER], "lite") && !jv_eq(f[M_TIER], "full")) {
		snprintf(why, whylen, "tier must be lite or full");
		goto bad;
	}
	for (i = 0; i < f[M_TARGET]->len; i++)
		dashes += f[M_TARGET]->str[i] == '-';
	if (dashes < 2) {
		snprintf(why, whylen, "target is not a target triple");
		goto bad;
	}
	if (f[M_RUNNER] && f[M_RUNNER]->type == JV_STR) {
		const char *problem = dep_problem(f[M_RUNNER]);

		if (problem) {
			snprintf(why, whylen, "runner %s", problem);
			goto bad;
		}
	}
	if (f[M_RUNTIMES]) {
		for (i = 0; i < f[M_RUNTIMES]->n; i++) {
			const char *problem = dep_problem(f[M_RUNTIMES]->items[i]);

			if (problem) {
				snprintf(why, whylen, "runtime dependency %s", problem);
				goto bad;
			}
		}
	}
	has_runner = schema >= 3 && !is_service && !is_runtime &&
		     f[M_RUNNER] && f[M_RUNNER]->type == JV_STR;
	if (is_runtime) {
		if (!f[M_ROOTFS] || f[M_ROOTFS]->type != JV_STR || blank(f[M_ROOTFS])) {
			snprintf(why, whylen, "%s is a runtime and must declare rootfs",
				 f[M_ID]->str);
			goto bad;
		}
		if (f[M_ENTRY] && f[M_ENTRY]->type == JV_STR && f[M_ENTRY]->len > 0 &&
		    blank(f[M_ENTRY])) {
			snprintf(why, whylen, "manifest has no entry");
			goto bad;
		}
	} else if (has_runner) {
		if (f[M_ENTRY] && f[M_ENTRY]->type == JV_STR && f[M_ENTRY]->len > 0 &&
		    blank(f[M_ENTRY])) {
			snprintf(why, whylen, "manifest has no entry");
			goto bad;
		}
	} else {
		if (!f[M_ENTRY] || f[M_ENTRY]->type != JV_STR || blank(f[M_ENTRY])) {
			snprintf(why, whylen, "manifest has no entry");
			goto bad;
		}
	}
	for (k = M_ENTRY; k <= M_ICON; k++) {
		const char *problem;

		if (!f[k] || f[k]->type != JV_STR || (k == M_ENTRY && !f[k]->len))
			continue;
		problem = path_problem(f[k]);
		if (problem) {
			snprintf(why, whylen, "%s %s", m_field[k], problem);
			goto bad;
		}
	}
	if (f[M_ROOTFS] && f[M_ROOTFS]->type == JV_STR) {
		const char *problem;

		if (is_service) {
			snprintf(why, whylen, "%s is a service, which cannot have rootfs",
				 f[M_ID]->str);
			goto bad;
		}
		problem = path_problem(f[M_ROOTFS]);
		if (problem) {
			snprintf(why, whylen, "rootfs %s", problem);
			goto bad;
		}
	}
	if (f[M_PAYLOAD] && f[M_PAYLOAD]->type == JV_STR) {
		const char *problem;

		if (is_service || is_runtime) {
			snprintf(why, whylen, "%s cannot declare payload", f[M_ID]->str);
			goto bad;
		}
		problem = single_filename_problem(f[M_PAYLOAD]);
		if (problem) {
			snprintf(why, whylen, "payload %s", problem);
			goto bad;
		}
	}
	if (f[M_MOUNT_NAMES]) {
		for (i = 0; i < f[M_MOUNT_NAMES]->n; i++) {
			const char *problem = single_filename_problem(f[M_MOUNT_NAMES]->items[i]);

			if (problem) {
				snprintf(why, whylen, "mount_names entry %s", problem);
				goto bad;
			}
		}
	}
	if (f[M_CAPABILITIES] && f[M_CAPABILITIES]->n > 0) {
		int seen_caps[3] = { 0, 0, 0 };

		if (!is_service) {
			snprintf(why, whylen, "%s is not a service; only services may declare capabilities",
				 f[M_ID]->str);
			goto bad;
		}
		for (i = 0; i < f[M_CAPABILITIES]->n; i++) {
			for (j = 0; j < 3; j++)
				if (jv_eq(f[M_CAPABILITIES]->items[i], caps[j]))
					break;
			if (j == 3) {
				snprintf(why, whylen, "unsupported capability `%s`",
					 f[M_CAPABILITIES]->items[i]->str);
				goto bad;
			}
			if (seen_caps[j]) {
				snprintf(why, whylen, "duplicate capability `%s`", caps[j]);
				goto bad;
			}
			seen_caps[j] = 1;
		}
	}
	m->root = root;
	m->schema = schema;
	m->id = f[M_ID];
	m->name = f[M_NAME];
	m->version = f[M_VERSION];
	m->tier = f[M_TIER];
	m->target = f[M_TARGET];
	m->entry = (f[M_ENTRY] && f[M_ENTRY]->type == JV_STR && f[M_ENTRY]->len > 0) ?
		   f[M_ENTRY] : NULL;
	m->rootfs = (f[M_ROOTFS] && f[M_ROOTFS]->type == JV_STR) ? f[M_ROOTFS] : NULL;
	m->payload = (f[M_PAYLOAD] && f[M_PAYLOAD]->type == JV_STR) ? f[M_PAYLOAD] : NULL;
	m->runner = (f[M_RUNNER] && f[M_RUNNER]->type == JV_STR) ? f[M_RUNNER] : NULL;
	m->runtimes = f[M_RUNTIMES];
	m->settings = (f[M_SETTINGS] && f[M_SETTINGS]->type == JV_STR) ? f[M_SETTINGS] : NULL;
	m->service = is_service;
	m->runtime = is_runtime;
	return 0;
bad:
	json_free(root);
	return -1;
}

/* ---- origins.json and pending.json: Origin, Pending ---- */

struct origin_asset {
	struct jv *name;
	struct jv *mount;
	unsigned long long size;
	struct jv *sha256;
};

struct origin {
	struct jv *repo, *category, *version, *tag, *sha256;	/* category NULL: none */
	int has_rid;
	unsigned long long rid;
	int dev;
	struct origin_asset *assets;
	size_t nassets;
	struct jv *other;	/* what a newer launcher wrote, sorted */
};

static void origin_free(struct origin *o)
{
	size_t i;

	json_free(o->repo);
	json_free(o->category);
	json_free(o->version);
	json_free(o->tag);
	json_free(o->sha256);
	for (i = 0; i < o->nassets; i++) {
		json_free(o->assets[i].name);
		json_free(o->assets[i].mount);
		json_free(o->assets[i].sha256);
	}
	free(o->assets);
	json_free(o->other);
	memset(o, 0, sizeof(*o));
}

static void origin_copy(struct origin *dst, const struct origin *src)
{
	size_t i;

	*dst = *src;
	dst->repo = json_copy(src->repo);
	dst->category = src->category ? json_copy(src->category) : NULL;
	dst->version = json_copy(src->version);
	dst->tag = json_copy(src->tag);
	dst->sha256 = json_copy(src->sha256);
	dst->assets = NULL;
	dst->nassets = src->nassets;
	if (src->nassets > 0) {
		dst->assets = gc_xmalloc(src->nassets * sizeof(*dst->assets));
		for (i = 0; i < src->nassets; i++) {
			dst->assets[i].name = json_copy(src->assets[i].name);
			dst->assets[i].mount = json_copy(src->assets[i].mount);
			dst->assets[i].size = src->assets[i].size;
			dst->assets[i].sha256 = json_copy(src->assets[i].sha256);
		}
	}
	dst->other = json_copy(src->other);
}

enum { O_REPO, O_CATEGORY, O_RID, O_VERSION, O_TAG, O_SHA256, O_CHANNEL, O_ASSETS, O_COUNT };

static const char *const o_field[O_COUNT] = {
	"repo", "category", "repository_id", "version", "tag", "sha256", "channel", "assets",
};

static int parse_origin_assets(const struct jv *arr, struct origin *o)
{
	size_t i, j;

	if (!arr || arr->type == JV_NULL)
		return 0;
	if (arr->type != JV_ARR)
		return -1;
	if (!arr->n)
		return 0;
	o->assets = calloc(arr->n, sizeof(*o->assets));
	if (!o->assets) {
		fputs("gizlet-card: out of memory\n", stderr);
		exit(1);
	}
	for (i = 0; i < arr->n; i++) {
		const struct jv *ao = arr->items[i];
		const struct jv *af[4] = { NULL, NULL, NULL, NULL };
		static const char *const afields[4] = { "name", "mount", "size", "sha256" };

		if (ao->type != JV_OBJ)
			return -1;
		for (j = 0; j < ao->n; j++) {
			const struct jv *key = ao->keys[j], *val = ao->items[j];
			int k, ok;

			if (!json_is_string(key))
				return -1;
			for (k = 0; k < 4; k++)
				if (json_key_is(key, afields[k]))
					break;
			if (k == 4)
				continue;
			if (af[k])
				return -1;
			af[k] = val;
			switch (k) {
			case 0:
			case 3:
				ok = json_is_string(val);
				break;
			case 1:
				ok = opt_string(val);
				break;
			default:
				ok = val->type == JV_NUM && val->numkind == JN_U64;
			}
			if (!ok)
				return -1;
		}
		if (!af[0] || !af[2] || !af[3])
			return -1;
		o->assets[o->nassets].name = json_copy(af[0]);
		o->assets[o->nassets].mount = (af[1] && af[1]->type == JV_STR) ?
					      json_copy(af[1]) : json_new_string("");
		o->assets[o->nassets].size = af[2]->u;
		o->assets[o->nassets].sha256 = json_copy(af[3]);
		o->nassets++;
	}
	return 0;
}

/* An Origin as serde reads one: every string valid, unknown fields kept. */
static int parse_origin(const struct jv *v, struct origin *o)
{
	const struct jv *f[O_COUNT];
	size_t i;
	int k;

	memset(o, 0, sizeof(*o));
	memset(f, 0, sizeof(f));
	if (v->type != JV_OBJ)
		return -1;
	o->other = json_new_object(0);
	for (i = 0; i < v->n; i++) {
		const struct jv *key = v->keys[i], *item = v->items[i];
		int ok;

		if (!json_is_string(key))
			goto bad;
		for (k = 0; k < O_COUNT; k++)
			if (json_key_is(key, o_field[k]))
				break;
		if (k == O_COUNT) {
			if (!json_valid_value(item))
				goto bad;
			json_push(o->other, json_copy(key), json_copy(item));
			continue;
		}
		if (f[k])
			goto bad;
		f[k] = item;
		switch (k) {
		case O_CATEGORY:
			ok = opt_string(item);
			break;
		case O_RID:
			ok = item->type == JV_NULL ||
			     (item->type == JV_NUM && item->numkind == JN_U64);
			break;
		case O_CHANNEL:
			ok = json_valid_value(item);
			break;
		case O_ASSETS:
			ok = item->type == JV_NULL || item->type == JV_ARR;
			break;
		default:
			ok = json_is_string(item);
		}
		if (!ok)
			goto bad;
	}
	if (!f[O_REPO] || !f[O_VERSION] || !f[O_TAG] || !f[O_SHA256])
		goto bad;
	if (parse_origin_assets(f[O_ASSETS], o))
		goto bad;
	o->repo = json_copy(f[O_REPO]);
	o->category = f[O_CATEGORY] && f[O_CATEGORY]->type == JV_STR ?
		      json_copy(f[O_CATEGORY]) : NULL;
	o->has_rid = f[O_RID] && f[O_RID]->type == JV_NUM;
	o->rid = o->has_rid ? f[O_RID]->u : 0;
	o->version = json_copy(f[O_VERSION]);
	o->tag = json_copy(f[O_TAG]);
	o->sha256 = json_copy(f[O_SHA256]);
	o->dev = jv_eq(f[O_CHANNEL], "dev");
	json_normalize(o->other);
	return 0;
bad:
	origin_free(o);
	return -1;
}

/* serde's Serialize of an Origin: its fields in order, then the others. */
static struct jv *origin_value(const struct origin *o)
{
	struct jv *v = json_new_object(1);
	size_t i;

	json_push(v, json_new_string("repo"), json_copy(o->repo));
	json_push(v, json_new_string("category"),
		  o->category ? json_copy(o->category) : json_new_null());
	json_push(v, json_new_string("repository_id"),
		  o->has_rid ? json_new_u64(o->rid) : json_new_null());
	json_push(v, json_new_string("version"), json_copy(o->version));
	json_push(v, json_new_string("tag"), json_copy(o->tag));
	json_push(v, json_new_string("sha256"), json_copy(o->sha256));
	json_push(v, json_new_string("channel"), json_new_string(o->dev ? "dev" : "stable"));
	if (o->nassets > 0) {
		struct jv *arr = json_new_array();

		for (i = 0; i < o->nassets; i++) {
			struct jv *ao = json_new_object(1);

			json_push(ao, json_new_string("name"), json_copy(o->assets[i].name));
			json_push(ao, json_new_string("mount"), json_copy(o->assets[i].mount));
			json_push(ao, json_new_string("size"), json_new_u64(o->assets[i].size));
			json_push(ao, json_new_string("sha256"), json_copy(o->assets[i].sha256));
			json_push(arr, NULL, ao);
		}
		json_push(v, json_new_string("assets"), arr);
	}
	for (i = 0; i < o->other->n; i++)
		json_push(v, json_copy(o->other->keys[i]), json_copy(o->other->items[i]));
	return v;
}

/* BTreeMap<String, Origin> */
struct origins {
	size_t n;
	struct jv **ids;
	struct origin *o;
};

static void origins_free(struct origins *m)
{
	size_t i;

	for (i = 0; i < m->n; i++) {
		json_free(m->ids[i]);
		origin_free(&m->o[i]);
	}
	free(m->ids);
	free(m->o);
	memset(m, 0, sizeof(*m));
}

static long origins_find(const struct origins *m, const char *id)
{
	size_t i;

	for (i = 0; i < m->n; i++)
		if (jv_eq(m->ids[i], id))
			return (long) i;
	return -1;
}

/* Inserts or replaces; takes key and *o. */
static void origins_put(struct origins *m, struct jv *key, struct origin *o)
{
	size_t i;

	for (i = 0; i < m->n; i++)
		if (m->ids[i]->len == key->len && !memcmp(m->ids[i]->str, key->str, key->len)) {
			json_free(key);
			origin_free(&m->o[i]);
			m->o[i] = *o;
			memset(o, 0, sizeof(*o));
			return;
		}
	m->ids = realloc(m->ids, (m->n + 1) * sizeof(*m->ids));
	m->o = realloc(m->o, (m->n + 1) * sizeof(*m->o));
	if (!m->ids || !m->o) {
		fputs("gizlet-card: out of memory\n", stderr);
		exit(1);
	}
	m->ids[m->n] = key;
	m->o[m->n] = *o;
	memset(o, 0, sizeof(*o));
	m->n++;
}

static void origins_remove(struct origins *m, const char *id)
{
	long i = origins_find(m, id);

	if (i < 0)
		return;
	json_free(m->ids[i]);
	origin_free(&m->o[i]);
	memmove(m->ids + i, m->ids + i + 1, (m->n - i - 1) * sizeof(*m->ids));
	memmove(m->o + i, m->o + i + 1, (m->n - i - 1) * sizeof(*m->o));
	m->n--;
}

/* Store::origins: a file that does not parse reads as none. */
static void origins_parse(const char *data, size_t len, struct origins *m)
{
	struct jv *root = json_parse(data, len, NULL, 0);
	size_t i;

	memset(m, 0, sizeof(*m));
	if (!root || root->type != JV_OBJ) {
		json_free(root);
		return;
	}
	for (i = 0; i < root->n; i++) {
		struct origin o;

		if (!json_is_string(root->keys[i]) || parse_origin(root->items[i], &o)) {
			origins_free(m);
			break;
		}
		origins_put(m, json_copy(root->keys[i]), &o);
	}
	json_free(root);
}

/* serde_json::to_vec_pretty of the map. */
static void origins_text(const struct origins *m, struct sbuf *b)
{
	struct jv *top = json_new_object(0);
	size_t i;

	for (i = 0; i < m->n; i++)
		json_push(top, json_copy(m->ids[i]), origin_value(&m->o[i]));
	json_out(b, top, 1, 0);
	json_free(top);
}

struct pending {
	struct jv *id, *before;		/* before NULL: none */
	int has_origin, runtime;
	struct origin origin;
};

static void pending_free(struct pending *p)
{
	json_free(p->id);
	json_free(p->before);
	origin_free(&p->origin);
	memset(p, 0, sizeof(*p));
}

/* serde_json::from_slice::<Pending>: a map, or a sequence of its
 * fields; unknown fields ignored. */
static int parse_pending(const char *data, size_t len, struct pending *p)
{
	static const char *const names[4] = { "id", "origin", "before", "runtime" };
	const struct jv *f[4] = { NULL, NULL, NULL, NULL };
	struct jv *root = json_parse(data, len, NULL, 0);
	size_t i;
	int k;

	memset(p, 0, sizeof(*p));
	if (!root)
		return -1;
	if (root->type == JV_OBJ) {
		for (i = 0; i < root->n; i++) {
			if (!json_is_string(root->keys[i]))
				goto bad;
			for (k = 0; k < 4; k++)
				if (json_key_is(root->keys[i], names[k]))
					break;
			if (k == 4)
				continue;
			if (f[k])
				goto bad;
			f[k] = root->items[i];
		}
	} else if (root->type == JV_ARR && (root->n == 3 || root->n == 4)) {
		for (k = 0; k < (int) root->n; k++)
			f[k] = root->items[k];
	} else {
		goto bad;
	}
	if (!f[0] || !json_is_string(f[0]))
		goto bad;
	if (f[1] && f[1]->type != JV_NULL) {
		if (parse_origin(f[1], &p->origin))
			goto bad;
		p->has_origin = 1;
	}
	if (f[2] && f[2]->type != JV_NULL) {
		if (!json_is_string(f[2]))
			goto bad;
		p->before = json_copy(f[2]);
	}
	if (f[3]) {
		if (f[3]->type != JV_BOOL)
			goto bad;
		p->runtime = f[3]->boolean;
	}
	p->id = json_copy(f[0]);
	json_free(root);
	return 0;
bad:
	json_free(root);
	pending_free(p);
	return -1;
}

/* serde_json::to_vec(&Pending { id, origin, before, runtime }) */
static void pending_text(const char *id, const struct origin *o, const char *before,
			 int runtime, struct sbuf *b)
{
	struct jv *v = json_new_object(1);

	json_push(v, json_new_string("id"), json_new_string(id));
	json_push(v, json_new_string("origin"), o ? origin_value(o) : json_new_null());
	json_push(v, json_new_string("before"), before ? json_new_string(before) : json_new_null());
	json_push(v, json_new_string("runtime"), json_new_bool(runtime));
	json_out(b, v, 0, 0);
	json_free(v);
}

/* ---- the library: apps/ and runtimes/ as they are once recovery has run ---- */

struct dirs {
	ext2_ino_t device, packages, apps, services, runtimes, store, profiles;
};

static int dir_or_missing(ext2_ino_t parent, const char *name, const char *label,
			  ext2_ino_t *out)
{
	struct ext2_inode_large inode;
	ext2_ino_t ino;
	int rc = look(parent, name, &ino, &inode);

	*out = 0;
	if (rc < 0)
		return -1;
	if (rc)
		return 0;
	if (!LINUX_S_ISDIR(inode.i_mode))
		return gc_fail("invalid", "%s is not a folder", label);
	*out = ino;
	return 0;
}

static int open_dirs(struct dirs *d)
{
	memset(d, 0, sizeof(*d));
	if (dir_or_missing(EXT2_ROOT_INO, "device", "device", &d->device))
		return -1;
	if (!d->device)
		return gc_fail("invalid", "the card has no device folder");
	if (dir_or_missing(d->device, "packages", "device/packages", &d->packages) ||
	    dir_or_missing(d->packages, "apps", "device/packages/apps", &d->apps) ||
	    dir_or_missing(d->packages, "runtimes", "device/packages/runtimes", &d->runtimes) ||
	    dir_or_missing(d->device, "store", "device/store", &d->store) ||
	    subdir(d->packages, "services", &d->services) ||
	    subdir(EXT2_ROOT_INO, "profiles", &d->profiles))
		return -1;
	return 0;
}

static void format_stamp(char *out, size_t len, long long sec, long nsec)
{
	if (sec < 0)
		snprintf(out, len, "0.000000000");
	else
		snprintf(out, len, "%lld.%09ld", sec, nsec);
}

/* Library::load of the folder dir, which must hold `id`: its manifest and
 * install stamp. 0, or 1 when it does not load. */
static int load_app(ext2_ino_t dir, const char *id, struct manifest *m, char stamp[48])
{
	struct ext2_inode_large inode;
	ext2_ino_t ino;
	char *text, why[256];
	size_t len;
	long long sec;
	long nsec;
	int rc = look(dir, MANIFEST, &ino, &inode);

	if (rc)
		return rc;
	if (!LINUX_S_ISREG(inode.i_mode) || EXT2_I_SIZE(&inode) > MAX_SMALL)
		return 1;
	if (fsx_read_small(ino, MAX_SMALL, &text, &len))
		return -1;
	rc = !rust_utf8_ok(text, len) || parse_manifest(text, len, m, why, sizeof(why));
	free(text);
	if (rc)
		return 1;
	if (!jv_eq(m->id, id)) {
		manifest_free(m);
		return 1;
	}
	fsx_inode_mtime_ns(&inode, &sec, &nsec);
	format_stamp(stamp, 48, sec, nsec);
	return 0;
}

/* dir/<id> once Library::recover has run: <id>, or the backup .old-<id>
 * it puts back. 0 found, 1 neither. */
static int pkg_entry(ext2_ino_t dir, const char *id, ext2_ino_t *ino,
		     struct ext2_inode_large *inode, int *backup)
{
	char *old;
	int rc;

	*backup = 0;
	if (!dir)
		return 1;
	rc = look(dir, id, ino, inode);
	if (rc <= 0)
		return rc;
	old = concat3(".old-", id, "");
	rc = look(dir, old, ino, inode);
	free(old);
	if (!rc)
		*backup = 1;
	return rc;
}

/* <pkg_dir>/origin.json: 0 loaded, 1 absent/invalid, -1 error. */
static int load_runtime_origin_dir(ext2_ino_t pkg_dir, struct origin *o)
{
	struct jv *v;
	char *data;
	size_t len;
	int rc;

	memset(o, 0, sizeof(*o));
	rc = read_text(pkg_dir, "origin.json", MAX_SMALL, 0, &data, &len);
	if (rc)
		return rc;
	v = json_parse(data, len, NULL, 0);
	free(data);
	if (!v)
		return 1;
	rc = parse_origin(v, o);
	json_free(v);
	return rc ? 1 : 0;
}

/* store.rs install_stamp, once recovery has run: 0, 1 when `id` is not
 * installed (or does not load). */
static int stamp_of(const struct dirs *d, const char *id, size_t idlen, char stamp[48])
{
	struct ext2_inode_large inode;
	struct manifest m;
	ext2_ino_t ino;
	int backup, rc;

	if (!app_id_ok(id, idlen))
		return 1;
	rc = pkg_entry(d->apps, id, &ino, &inode, &backup);
	if (rc < 0)
		return -1;
	if (!rc && LINUX_S_ISDIR(inode.i_mode)) {
		rc = load_app(ino, id, &m, stamp);
		if (!rc) {
			rc = (!m.service && !m.runtime) ? 0 : 1;
			manifest_free(&m);
		}
		return rc;
	}
	rc = look(d->services, id, &ino, &inode);
	if (rc < 0)
		return -1;
	if (!rc && LINUX_S_ISDIR(inode.i_mode)) {
		rc = load_app(ino, id, &m, stamp);
		if (!rc) {
			rc = m.service ? 0 : 1;
			manifest_free(&m);
		}
		return rc;
	}
	rc = pkg_entry(d->runtimes, id, &ino, &inode, &backup);
	if (rc)
		return rc;
	if (!LINUX_S_ISDIR(inode.i_mode))
		return 1;
	rc = load_app(ino, id, &m, stamp);
	if (!rc) {
		rc = m.runtime ? 0 : 1;
		manifest_free(&m);
	}
	return rc;
}

/* ---- Store recovery ---- */

struct store_state {
	struct origins origins;	/* as they are once Store recovery has run */
	int pending;		/* pending.json is a file recovery deletes */
	int commit;		/* recovery writes origins.json */
	int rt_commit;		/* recovery writes/removes runtimes/<id>/origin.json */
	struct jv *rt_id;
	int rt_has_origin;
	struct origin rt_origin;
};

static void store_state_free(struct store_state *s)
{
	origins_free(&s->origins);
	json_free(s->rt_id);
	origin_free(&s->rt_origin);
	memset(s, 0, sizeof(*s));
}

static int write_runtime_origin(ext2_ino_t runtimes_dir, const char *id,
				int has_origin, const struct origin *o)
{
	struct ext2_inode_large inode;
	ext2_ino_t rt_ino, orig_ino;
	struct sbuf b = { NULL, 0, 0 };
	struct jv *v;
	int rc;

	if (!runtimes_dir)
		return 0;
	rc = look(runtimes_dir, id, &rt_ino, &inode);
	if (rc < 0)
		return -1;
	if (rc || !LINUX_S_ISDIR(inode.i_mode))
		return 0;
	if (!has_origin) {
		rc = look(rt_ino, "origin.json", &orig_ino, NULL);
		if (rc < 0)
			return -1;
		return rc ? 0 : fsx_remove(rt_ino, "origin.json");
	}
	v = origin_value(o);
	json_out(&b, v, 1, 0);
	json_free(v);
	rc = fsx_write_atomic_mode(rt_ino, "origin.json", GC_PACKAGE_FILE_MODE, b.s, b.len);
	sbuf_free(&b);
	return rc;
}

static int store_state(const struct dirs *d, struct store_state *s)
{
	struct ext2_inode_large inode;
	struct pending p;
	ext2_ino_t ino;
	char *data, stamp[48];
	size_t len;
	int rc;

	memset(s, 0, sizeof(*s));
	rc = read_text(d->store, "origins.json", MAX_SMALL, 0, &data, &len);
	if (rc < 0)
		return -1;
	if (!rc) {
		origins_parse(data, len, &s->origins);
		free(data);
	}
	rc = look(d->store, "pending.json", &ino, &inode);
	if (rc < 0)
		return -1;
	if (rc || !LINUX_S_ISREG(inode.i_mode))
		return 0;
	s->pending = 1;
	rc = read_text(d->store, "pending.json", MAX_SMALL, 0, &data, &len);
	if (rc)
		return rc < 0 ? -1 : 0;
	rc = parse_pending(data, len, &p);
	free(data);
	if (rc)
		return 0;
	rc = memchr(p.id->str, 0, p.id->len) ? 1 : stamp_of(d, p.id->str, p.id->len, stamp);
	if (rc < 0) {
		pending_free(&p);
		return -1;
	}
	if (!rc && !(p.before && jv_eq(p.before, stamp))) {
		int is_rt = p.runtime;

		if (!is_rt && app_id_ok(p.id->str, p.id->len)) {
			struct manifest rm;
			char rstamp[48];
			int backup, lrc;

			lrc = pkg_entry(d->runtimes, p.id->str, &ino, &inode, &backup);
			if (lrc < 0) {
				pending_free(&p);
				return -1;
			}
			if (!lrc && LINUX_S_ISDIR(inode.i_mode) &&
			    load_app(ino, p.id->str, &rm, rstamp) == 0) {
				is_rt = rm.runtime;
				manifest_free(&rm);
			}
		}
		if (is_rt) {
			s->rt_commit = 1;
			s->rt_id = p.id;
			p.id = NULL;
			s->rt_has_origin = p.has_origin;
			if (p.has_origin)
				origin_copy(&s->rt_origin, &p.origin);
		} else {
			/* The install landed: its origin is recorded. */
			s->commit = 1;
			if (p.has_origin) {
				origins_put(&s->origins, p.id, &p.origin);
				p.id = NULL;
			} else {
				origins_remove(&s->origins, p.id->str);
			}
		}
	}
	pending_free(&p);
	return 0;
}

static int write_origins(const struct dirs *d, const struct origins *m)
{
	struct sbuf b = { NULL, 0, 0 };
	int rc;

	origins_text(m, &b);
	rc = fsx_write_atomic(d->store, "origins.json", b.s, b.len);
	sbuf_free(&b);
	return rc;
}

/* What remove_dir_all removes: a folder or a symbolic link. */
static int removable(ext2_ino_t ino)
{
	struct ext2_inode_large inode;

	if (fsx_read_inode(ino, &inode))
		return -1;
	return LINUX_S_ISDIR(inode.i_mode) || LINUX_S_ISLNK(inode.i_mode);
}

static int recover_dir(ext2_ino_t dir)
{
	struct fsx_entry *e;
	size_t n, i;
	int rc = 0;

	if (!dir)
		return 0;
	if (fsx_list(dir, &e, &n))
		return -1;
	for (i = 0; i < n && !rc; i++) {
		const char *name = e[i].name;
		ext2_ino_t ino;
		int r;

		if (!strncmp(name, ".install-", 9) || !strncmp(name, ".remove-", 8)) {
			r = removable(e[i].ino);
			rc = r < 0 || (r && fsx_remove(dir, name));
			continue;
		}
		if (strncmp(name, ".old-", 5) || !app_id_ok(name + 5, strlen(name + 5)))
			continue;
		r = look(dir, name + 5, &ino, NULL);
		if (r < 0) {
			rc = -1;
		} else if (!r) {
			r = removable(e[i].ino);
			rc = r < 0 || (r && fsx_remove(dir, name));
		} else {
			rc = fsx_rename(dir, name, name + 5);
		}
	}
	fsx_free_list(e, n);
	return rc ? -1 : 0;
}

/*
 * Library::recover for apps/ and runtimes/ (services/ is left to the handheld):
 * staging and removal folders go, a backup beside its package goes, a backup
 * without one goes back in place. Then Store::recover.
 */
static int recover(const struct dirs *d, struct store_state *s)
{
	if (recover_dir(d->apps) || recover_dir(d->runtimes))
		return -1;
	if (s->commit && write_origins(d, &s->origins))
		return -1;
	if (s->rt_commit && write_runtime_origin(d->runtimes, s->rt_id->str,
						 s->rt_has_origin, &s->rt_origin))
		return -1;
	if (s->pending && fsx_remove(d->store, "pending.json"))
		return -1;
	s->commit = s->rt_commit = s->pending = 0;
	return 0;
}

/* ---- profiles and stars ---- */

/* Profiles::load: profiles/<id>/profile.ini, read as text; its created
 * time. 0, or 1 when it does not load. */
static int profile_load(ext2_ino_t profiles, const char *id, unsigned long long *created)
{
	const char *line;
	size_t len, pos = 0, n;
	ext2_ino_t dir;
	char *text;
	int rc;

	if (!hex_lower(id, strlen(id), 16))
		return 1;
	if (subdir(profiles, id, &dir))
		return -1;
	if (!dir)
		return 1;
	rc = read_text(dir, "profile.ini", MAX_SMALL, 1, &text, &len);
	if (rc)
		return rc;
	*created = 0;
	while (next_line(text, len, &pos, &line, &n)) {
		const char *eq = memchr(line, '=', n), *k, *v;
		size_t kl, vl;
		unsigned long long c;

		if (!eq)
			continue;
		k = rust_trim(line, (size_t) (eq - line), &kl);
		if (kl != 7 || memcmp(k, "created", 7))
			continue;
		v = rust_trim(eq + 1, n - (size_t) (eq + 1 - line), &vl);
		*created = u64_parse(v, vl, &c) ? 0 : c;
	}
	free(text);
	return 0;
}

/* What gizlet-mount-data mounts next: the profile device/boot-profile
 * names, else the oldest by created (ties by ID). NULL with none. */
static int boot_profile(const struct dirs *d, char **out)
{
	unsigned long long created, best_created = 0;
	struct fsx_entry *e;
	size_t n, i, len, tl;
	char *text, *best = NULL;
	const char *t;
	int rc;

	*out = NULL;
	if (!d->profiles)
		return 0;
	rc = read_text(d->device, "boot-profile", MAX_SMALL, 1, &text, &len);
	if (rc < 0)
		return -1;
	if (!rc) {
		t = rust_trim(text, len, &tl);
		if (hex_lower(t, tl, 16)) {
			char id[17];

			memcpy(id, t, 16);
			id[16] = 0;
			rc = profile_load(d->profiles, id, &created);
			if (rc < 0) {
				free(text);
				return -1;
			}
			if (!rc) {
				free(text);
				*out = gc_strdup(id);
				return 0;
			}
		}
		free(text);
	}
	if (fsx_list(d->profiles, &e, &n))
		return -1;
	for (i = 0; i < n; i++) {
		rc = profile_load(d->profiles, e[i].name, &created);
		if (rc < 0) {
			fsx_free_list(e, n);
			free(best);
			return -1;
		}
		if (rc)
			continue;
		if (!best || created < best_created ||
		    (created == best_created && strcmp(e[i].name, best) < 0)) {
			free(best);
			best = gc_strdup(e[i].name);
			best_created = created;
		}
	}
	fsx_free_list(e, n);
	*out = best;
	return 0;
}

char *install_boot_profile(void)
{
	struct dirs d;
	char *id = NULL;

	if (open_dirs(&d) || boot_profile(&d, &id)) {
		gc_clear_error();
		return NULL;
	}
	return id;
}

/* The folder whose inbox-stars star() writes: profiles/<p>/launcher, else
 * device; *dir 0 while it is still to be made (launcher). */
static int stars_dir(const struct dirs *d, char **profile, ext2_ino_t *pdir, ext2_ino_t *dir)
{
	*pdir = *dir = 0;
	if (boot_profile(d, profile))
		return -1;
	if (!*profile) {
		*dir = d->device;
		return 0;
	}
	if (subdir(d->profiles, *profile, pdir))
		return -1;
	return dir_or_missing(*pdir, "launcher", "the profile's launcher folder", dir);
}

/* inbox.rs star: id added, once, to inbox-stars (valid IDs, each once, in
 * order, each followed by \n), rewritten only when it is not there. */
static int star(ext2_ino_t dir, const char *id)
{
	struct sbuf b = { NULL, 0, 0 };
	const char *line, *t;
	size_t len = 0, pos = 0, n, tl;
	char *text = NULL;
	int rc, found = 0;

	rc = read_text(dir, "inbox-stars", MAX_SMALL, 1, &text, &len);
	if (rc < 0)
		return -1;
	if (rc)
		len = 0;
	sbuf_add(&b, "", 0);
	while (!rc && next_line(text, len, &pos, &line, &n)) {
		t = rust_trim(line, n, &tl);
		if (!app_id_ok(t, tl))
			continue;
		/* each once: compare with the lines kept so far */
		{
			size_t p = 0, keep = 0;

			while (p < b.len) {
				const char *nl = memchr(b.s + p, '\n', b.len - p);
				size_t l = (size_t) (nl - (b.s + p));

				if (l == tl && !memcmp(b.s + p, t, tl))
					keep = 1;
				p += l + 1;
			}
			if (keep)
				continue;
		}
		if (tl == strlen(id) && !memcmp(t, id, tl))
			found = 1;
		sbuf_add(&b, t, tl);
		sbuf_add(&b, "\n", 1);
	}
	free(text);
	if (!found) {
		sbuf_add(&b, id, strlen(id));
		sbuf_add(&b, "\n", 1);
		rc = fsx_write_atomic(dir, "inbox-stars", b.s, b.len);
	} else {
		rc = 0;
	}
	sbuf_free(&b);
	return rc;
}

/* ---- the package ---- */

struct pkg {
	struct src src;
	struct host_file *host;
	struct fsx_reader *reader;
	struct zentry *e;
	size_t n;
	unsigned char (*sha)[32];
	const char *label;
};

static void pkg_close(struct pkg *pk)
{
	if (pk->host)
		host_close(pk->host);
	fsx_reader_close(pk->reader);
	zip_free_entries(pk->e, pk->n);
	free(pk->sha);
	memset(pk, 0, sizeof(*pk));
}

struct req_asset {
	const char *name;
	const char *mount;		/* "" when omitted or null */
	unsigned long long size;
	char sha[65];			/* lowercase hex */
	unsigned char digest[32];
	const char *src;		/* host path, or NULL */
	const char *inbox;		/* device/inbox filename (.gzla), or NULL */
	int reuse;
};

struct req {
	const char *src, *inbox, *app;
	unsigned long long size;
	char sha[65];
	unsigned char digest[32];
	int has_origin, has_rid, has_category, dev, favorite;
	const char *repo, *category, *tag;
	unsigned long long rid;
	struct req_asset assets[MAX_ASSETS];
	size_t nassets;
};

struct reused_file {
	char *rel;			/* path inside .gzla */
	char *mounted;			/* <mount>/<rel> or <rel> */
	ext2_ino_t ino;
	unsigned long long size;
	unsigned char sha[32];
};

struct asset_pkg {
	const struct req_asset *req;
	int reusing;			/* 1: hard-link on-card files; 0: unpack from pk */
	struct pkg pk;
	char *sums_data;		/* CHECKSUMS written to .gizlet/assets/<name>.CHECKSUMS */
	size_t sums_len;
	struct reused_file *rfiles;
	size_t nrfiles;
};

static void asset_pkg_close(struct asset_pkg *ap)
{
	size_t i;

	pkg_close(&ap->pk);
	free(ap->sums_data);
	for (i = 0; i < ap->nrfiles; i++) {
		free(ap->rfiles[i].rel);
		free(ap->rfiles[i].mounted);
	}
	free(ap->rfiles);
	memset(ap, 0, sizeof(*ap));
}

static int whole_number(const cJSON *v, unsigned long long *out)
{
	double d;

	if (!cJSON_IsNumber(v))
		return -1;
	d = v->valuedouble;
	if (!(d >= 0) || d > 9007199254740992.0 || d != (double) (unsigned long long) d)
		return -1;
	*out = (unsigned long long) d;
	return 0;
}

static int app_arg(const cJSON *args, const char **app)
{
	const cJSON *v = cJSON_GetObjectItemCaseSensitive(args, "app");

	*app = cJSON_GetStringValue(v);
	if (!*app)
		return gc_fail("invalid", "app must name the app's ID");
	if (!app_id_ok(*app, strlen(*app)))
		return gc_fail("invalid", "%s is not an app ID", *app);
	return 0;
}

/* inbox.rs plain_name, for a package: no folders, no leading dot, .gzl. */
static int inbox_name_ok(const char *s)
{
	size_t n = strlen(s);

	return n > 4 && n <= 255 && s[0] != '.' && !strpbrk(s, "/\\") &&
	       !strcmp(s + n - 4, ".gzl");
}

/* For a companion asset pack in device/inbox/: no folders, no leading dot, .gzla. */
static int inbox_asset_name_ok(const char *s)
{
	size_t n = strlen(s);

	return n > 5 && n <= 255 && s[0] != '.' && !strpbrk(s, "/\\") &&
	       gc_utf8_valid(s, n) && !strcmp(s + n - 5, ".gzla");
}

static int parse_install(const cJSON *args, struct req *r)
{
	const cJSON *src = cJSON_GetObjectItemCaseSensitive(args, "src");
	const cJSON *inbox = cJSON_GetObjectItemCaseSensitive(args, "inbox");
	const cJSON *origin = cJSON_GetObjectItemCaseSensitive(args, "origin");
	const cJSON *fav = cJSON_GetObjectItemCaseSensitive(args, "favorite");
	const cJSON *assets = cJSON_GetObjectItemCaseSensitive(args, "assets");
	const char *sha = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(args, "sha256"));

	memset(r, 0, sizeof(r[0]));
	if (app_arg(args, &r->app))
		return -1;
	r->src = cJSON_GetStringValue(src);
	r->inbox = cJSON_GetStringValue(inbox);
	if ((src && !r->src) || (inbox && !r->inbox) || !r->src == !r->inbox)
		return gc_fail("invalid", "install takes src (a file on the computer) or inbox (a package in device/inbox)");
	if (r->inbox && !inbox_name_ok(r->inbox))
		return gc_fail("invalid", "%s is not a package's name in device/inbox", r->inbox);
	if (whole_number(cJSON_GetObjectItemCaseSensitive(args, "size"), &r->size))
		return gc_fail("invalid", "size must be the package's size in bytes");
	/* Either case; the origin records it in lowercase, as the Store does. */
	if (parse_hex64(sha, r->sha, r->digest))
		return gc_fail("invalid", "sha256 must be 64 hex digits");
	if (origin && !cJSON_IsNull(origin)) {
		const char *channel;
		const cJSON *rid, *cat, *tag;

		if (!cJSON_IsObject(origin))
			return gc_fail("invalid", "origin must be an object or null");
		r->has_origin = 1;
		r->repo = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(origin, "repo"));
		if (!r->repo || !repo_ok(r->repo))
			return gc_fail("invalid", "origin.repo must be github.com/<owner>/<repo> or gizlet.io/<owner>/<slug>");
		rid = cJSON_GetObjectItemCaseSensitive(origin, "repository_id");
		if (rid && !cJSON_IsNull(rid)) {
			if (whole_number(rid, &r->rid))
				return gc_fail("invalid", "origin.repository_id must be a number");
			r->has_rid = 1;
		}
		cat = cJSON_GetObjectItemCaseSensitive(origin, "category");
		if (cat) {
			if (cJSON_IsString(cat)) {
				r->has_category = 1;
				r->category = cat->valuestring;
			} else if (cJSON_IsNull(cat)) {
				r->has_category = 1;
				r->category = NULL;
			} else {
				return gc_fail("invalid", "origin.category must be a string or null");
			}
		}
		tag = cJSON_GetObjectItemCaseSensitive(origin, "tag");
		if (tag && !cJSON_IsNull(tag)) {
			if (!cJSON_IsString(tag) || !tag->valuestring[0])
				return gc_fail("invalid", "origin.tag must be a non-empty string");
			r->tag = tag->valuestring;
		}
		channel = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(origin, "channel"));
		if (!channel || (strcmp(channel, "stable") && strcmp(channel, "dev")))
			return gc_fail("invalid", "origin.channel must be stable or dev");
		r->dev = !strcmp(channel, "dev");
	}
	if (fav && !cJSON_IsNull(fav)) {
		if (!cJSON_IsBool(fav))
			return gc_fail("invalid", "favorite must be true or false");
		r->favorite = cJSON_IsTrue(fav);
	}
	if (assets && !cJSON_IsNull(assets)) {
		const cJSON *it;
		int count;

		if (!cJSON_IsArray(assets))
			return gc_fail("invalid", "assets must be an array");
		count = cJSON_GetArraySize(assets);
		if (count > MAX_ASSETS)
			return gc_fail("invalid", "at most %d assets are allowed", MAX_ASSETS);
		cJSON_ArrayForEach(it, assets) {
			struct req_asset *a = &r->assets[r->nassets];
			const cJSON *v_mount, *v_src, *v_inbox, *v_reuse;
			const char *aname, *asha;
			size_t j;

			if (!cJSON_IsObject(it))
				return gc_fail("invalid", "each asset must be an object");
			aname = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(it, "name"));
			if (!aname || !gc_asset_name_ok(aname, strlen(aname)))
				return gc_fail("invalid", "invalid asset name %s", aname ? aname : "(none)");
			for (j = 0; j < r->nassets; j++)
				if (!strcmp(r->assets[j].name, aname))
					return gc_fail("invalid", "duplicate asset name %s", aname);
			a->name = aname;
			v_mount = cJSON_GetObjectItemCaseSensitive(it, "mount");
			if (!v_mount || cJSON_IsNull(v_mount)) {
				a->mount = "";
			} else if (!cJSON_IsString(v_mount) ||
				   !gc_asset_mount_ok(v_mount->valuestring, strlen(v_mount->valuestring))) {
				return gc_fail("invalid", "asset %s has an invalid mount path", aname);
			} else {
				a->mount = v_mount->valuestring;
			}
			if (whole_number(cJSON_GetObjectItemCaseSensitive(it, "size"), &a->size))
				return gc_fail("invalid", "asset %s: size must be a whole number", aname);
			asha = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(it, "sha256"));
			if (parse_hex64(asha, a->sha, a->digest))
				return gc_fail("invalid", "asset %s: sha256 must be 64 hex digits", aname);
			v_src = cJSON_GetObjectItemCaseSensitive(it, "src");
			if (v_src && !cJSON_IsNull(v_src)) {
				if (!cJSON_IsString(v_src) || !v_src->valuestring[0])
					return gc_fail("invalid", "asset %s: bad src", aname);
				a->src = v_src->valuestring;
			}
			v_inbox = cJSON_GetObjectItemCaseSensitive(it, "inbox");
			if (v_inbox && !cJSON_IsNull(v_inbox)) {
				if (!cJSON_IsString(v_inbox) || !inbox_asset_name_ok(v_inbox->valuestring))
					return gc_fail("invalid", "asset %s: bad inbox filename", aname);
				a->inbox = v_inbox->valuestring;
			}
			v_reuse = cJSON_GetObjectItemCaseSensitive(it, "reuse");
			if (v_reuse && !cJSON_IsNull(v_reuse)) {
				if (!cJSON_IsBool(v_reuse))
					return gc_fail("invalid", "asset %s: reuse must be true or false", aname);
				a->reuse = cJSON_IsTrue(v_reuse);
			}
			if (a->src && a->inbox)
				return gc_fail("invalid", "asset %s cannot specify both src and inbox", aname);
			if (!a->src && !a->inbox && !a->reuse)
				return gc_fail("invalid", "asset %s must specify src, inbox, or reuse", aname);
			r->nassets++;
		}
	}
	return 0;
}

/* Opens an archive (.gzl or .gzla) from host src or device/inbox/, checks its
 * size and SHA-256 (as the inbox does). */
static int open_archive(const struct dirs *d, const char *src, const char *inbox_name,
			unsigned long long size, const unsigned char expect[32],
			struct pkg *pk, uint64_t *prog_done, uint64_t *prog_total)
{
	unsigned char *buf, digest[32];
	struct sha256 sha;
	unsigned long long off = 0;
	int rc = 0;

	if (src) {
		struct host_stat st;

		if (host_lstat(src, &st))
			return host_fail("reading", src);
		if (st.type != HOST_FILE)
			return gc_fail("invalid", "%s is not a regular file", src);
		if (st.size != size)
			return gc_fail("checksum", "%s has %llu bytes, not %llu", src, st.size, size);
		pk->host = host_open_read(src);
		if (!pk->host)
			return host_fail("opening", src);
		pk->src.pread = host_pread;
		pk->src.priv = pk->host;
		pk->label = host_basename(src);
	} else {
		struct ext2_inode_large inode;
		ext2_ino_t inbox, ino;

		if (subdir(d->device, "inbox", &inbox))
			return -1;
		rc = look(inbox, inbox_name, &ino, &inode);
		if (rc < 0)
			return -1;
		if (rc)
			return gc_fail("not_found", "%s is not in device/inbox", inbox_name);
		if (!LINUX_S_ISREG(inode.i_mode))
			return gc_fail("invalid", "device/inbox/%s is not a file", inbox_name);
		if (EXT2_I_SIZE(&inode) != size)
			return gc_fail("checksum", "device/inbox/%s has %llu bytes, not %llu",
				       inbox_name, (unsigned long long) EXT2_I_SIZE(&inode), size);
		if (fsx_reader_open(ino, &pk->reader))
			return -1;
		pk->src.pread = fsx_reader_pread;
		pk->src.priv = pk->reader;
		pk->label = inbox_name;
	}
	pk->src.size = size;
	if (*prog_done + size > *prog_total)
		*prog_total = *prog_done + size;
	sha256_init(&sha);
	buf = gc_xmalloc(1u << 20);
	while (off < size && !rc) {
		size_t want = size - off < (1u << 20) ? (size_t) (size - off) : (1u << 20), got;

		if (gc_check_stop() || pk->src.pread(pk->src.priv, off, buf, want, &got)) {
			rc = -1;
		} else if (got != want) {
			rc = gc_fail("checksum", "%s changed while it was read", pk->label);
		} else {
			sha256_update(&sha, buf, got);
			off += got;
			*prog_done += got;
			gc_progress(*prog_done, *prog_total, pk->label);
		}
	}
	free(buf);
	if (rc)
		return -1;
	sha256_final(&sha, digest);
	if (memcmp(digest, expect, 32))
		return gc_fail("checksum", "%s does not match its SHA-256", pk->label);
	return 0;
}

/* An entry's data as unpack reads it: at most size + 1 bytes. */
static int read_entry(struct pkg *pk, const struct zentry *e, int check_name,
		      int (*cb)(void *, const unsigned char *, size_t), void *priv,
		      unsigned long long *count)
{
	unsigned long long limit = e->size + 1, total = 0;
	unsigned char *buf;
	struct zstream *z = zip_stream(&pk->src, e, check_name);
	int rc = 0;

	if (!z)
		return -1;
	buf = gc_xmalloc(1u << 18);
	while (total < limit) {
		size_t want = limit - total < (1u << 18) ? (size_t) (limit - total) : (1u << 18);
		long long n;

		if (gc_check_stop()) {
			rc = -1;
			break;
		}
		n = zip_read(z, buf, want);
		if (n < 0) {
			rc = -1;
			break;
		}
		if (n == 0)
			break;
		if (cb && cb(priv, buf, (size_t) n)) {
			rc = -1;
			break;
		}
		total += (unsigned long long) n;
	}
	free(buf);
	zip_close(z);
	*count = total;
	return rc;
}

struct grab {
	unsigned char *data;
	size_t len, max;
};

static int grab_cb(void *priv, const unsigned char *data, size_t len)
{
	struct grab *g = priv;
	size_t n = g->max - g->len < len ? g->max - g->len : len;

	memcpy(g->data + g->len, data, n);
	g->len += n;
	return 0;
}

static size_t find_file(const struct pkg *pk, const char *name, size_t len)
{
	size_t i;

	for (i = 0; i < pk->n; i++)
		if (!pk->e[i].dir && strlen(pk->e[i].name) == len && !memcmp(pk->e[i].name, name, len))
			return i;
	return (size_t) -1;
}

/* apps.rs package_manifest: the manifest read without unpacking. */
static int package_manifest(struct pkg *pk, struct manifest *m)
{
	size_t i = find_file(pk, MANIFEST, strlen(MANIFEST)), llen;
	struct grab g;
	unsigned long long got;
	char why[256], *lossy;
	int rc;

	if (i == (size_t) -1)
		return gc_fail("invalid", "%s has no manifest.json", pk->label);
	if (pk->e[i].size > MAX_MANIFEST_BYTES)
		return gc_fail("invalid", "%s has a manifest.json larger than 64 KiB", pk->label);
	g.max = (size_t) pk->e[i].size + 1;
	g.data = gc_xmalloc(g.max);
	g.len = 0;
	if (read_entry(pk, &pk->e[i], 0, grab_cb, &g, &got) || got != pk->e[i].size) {
		free(g.data);
		return gc_fail("invalid", "%s has a damaged entry for manifest.json", pk->label);
	}
	lossy = rust_lossy(g.data, g.len, &llen);
	free(g.data);
	rc = parse_manifest(lossy, llen, m, why, sizeof(why));
	free(lossy);
	if (rc)
		return gc_fail("invalid", "%s: %s", pk->label, why);
	return 0;
}

/* needs_loader, from the entry's bytes as they stream past. */
struct elf {
	unsigned char head[64];
	unsigned long long pos, phoff, size;
	size_t phentsize, phnum, tlen;
	unsigned char *table;
	int state;		/* 0 reading the header, 1 the table, 2 not ELF64 LE */
};

static unsigned long long le64(const unsigned char *p)
{
	unsigned long long v = 0;
	int i;

	for (i = 7; i >= 0; i--)
		v = v << 8 | p[i];
	return v;
}

static void elf_copy(struct elf *x, unsigned long long at, const unsigned char *data, size_t len)
{
	unsigned long long lo = at > x->phoff ? at : x->phoff;
	unsigned long long hi = at + len < x->phoff + x->tlen ? at + len : x->phoff + x->tlen;

	if (lo < hi)
		memcpy(x->table + (lo - x->phoff), data + (lo - at), (size_t) (hi - lo));
}

static int elf_cb(void *priv, const unsigned char *data, size_t len)
{
	struct elf *x = priv;

	if (x->pos < 64) {
		size_t n = 64 - x->pos < len ? (size_t) (64 - x->pos) : len;

		memcpy(x->head + x->pos, data, n);
	}
	if (x->state == 0 && x->pos + len >= 64) {
		const unsigned char *h = x->head;

		x->phoff = le64(h + 32);
		x->phentsize = h[54] | (size_t) h[55] << 8;
		x->phnum = h[56] | (size_t) h[57] << 8;
		if (memcmp(h, "\177ELF", 4) || h[4] != 2 || h[5] != 1 || x->phentsize < 4 ||
		    x->phnum > 512 || x->phoff > x->size ||
		    (unsigned long long) x->phentsize * x->phnum > x->size - x->phoff) {
			x->state = 2;
		} else {
			x->state = 1;
			x->tlen = x->phentsize * x->phnum;
			x->table = gc_xmalloc(x->tlen ? x->tlen : 1);
			elf_copy(x, 0, x->head, 64);
		}
	}
	if (x->state == 1)
		elf_copy(x, x->pos, data, len);
	x->pos += len;
	return 0;
}

static int elf_needs_loader(const struct elf *x)
{
	size_t i;

	if (x->state != 1 || x->size < 64)
		return 0;
	for (i = 0; i + x->phentsize <= x->tlen; i += x->phentsize) {
		const unsigned char *p = x->table + i;

		if ((p[0] | p[1] << 8 | p[2] << 16 | (unsigned long) p[3] << 24) == 3)
			return 1;
	}
	return 0;
}

/* What pass one found. */
struct scan {
	unsigned long long files, bytes;
	size_t dirs;			/* folders unpacking makes, the root not counted */
	unsigned long long blocks;	/* what it takes on the card */
};

struct hashing {
	struct sha256 sha;
	uint64_t *done, *total;
	const char *label;
	struct grab *grab;
	struct elf *elf;
};

static int hash_cb(void *priv, const unsigned char *data, size_t len)
{
	struct hashing *h = priv;

	sha256_update(&h->sha, data, len);
	if (h->grab)
		grab_cb(h->grab, data, len);
	if (h->elf)
		elf_cb(h->elf, data, len);
	*h->done += len;
	gc_progress(*h->done, *h->total, h->label);
	return 0;
}

static int cmp_name(const void *a, const void *b)
{
	return strcmp(*(char *const *) a, *(char *const *) b);
}

/* The folders unpacking creates: every folder entry and every parent. */
static size_t count_dirs(const struct pkg *pk)
{
	char **all = NULL;
	size_t n = 0, cap = 0, i, unique = 0;

	for (i = 0; i < pk->n; i++) {
		char *name = pk->e[i].name, *p;

		for (p = name; ; p++) {
			if (*p == '/' || (!*p && pk->e[i].dir)) {
				if (n == cap) {
					cap = cap ? cap * 2 : 64;
					all = realloc(all, cap * sizeof(*all));
					if (!all) {
						fputs("gizlet-card: out of memory\n", stderr);
						exit(1);
					}
				}
				all[n] = gc_xmalloc((size_t) (p - name) + 1);
				memcpy(all[n], name, (size_t) (p - name));
				all[n][p - name] = 0;
				n++;
			}
			if (!*p)
				break;
		}
	}
	if (n)
		qsort(all, n, sizeof(*all), cmp_name);
	for (i = 0; i < n; i++) {
		if (!i || strcmp(all[i], all[i - 1]))
			unique++;
	}
	for (i = 0; i < n; i++)
		free(all[i]);
	free(all);
	return unique;
}

/* unpack's CHECKSUMS rules, against the hashes of pass one. */
static int verify_checksums(struct pkg *pk, const char *text, size_t len)
{
	static const char hex[] = "0123456789abcdef";
	char **names;
	size_t *index, nfiles = 0, i, pos = 0, n;
	unsigned char *checked;
	const char *line;
	int rc = 0;

	if (!rust_utf8_ok(text, len))
		return gc_fail("checksum", "%s: CHECKSUMS is not UTF-8", pk->label);
	names = gc_xmalloc((pk->n ? pk->n : 1) * sizeof(*names));
	for (i = 0; i < pk->n; i++)
		if (!pk->e[i].dir && strcmp(pk->e[i].name, CHECKSUMS))
			names[nfiles++] = pk->e[i].name;
	qsort(names, nfiles, sizeof(*names), cmp_name);
	index = gc_xmalloc((nfiles ? nfiles : 1) * sizeof(*index));
	for (i = 0; i < nfiles; i++)
		index[i] = find_file(pk, names[i], strlen(names[i]));
	checked = calloc(nfiles ? nfiles : 1, 1);
	if (!checked) {
		fputs("gizlet-card: out of memory\n", stderr);
		exit(1);
	}
	while (!rc && next_line(text, len, &pos, &line, &n)) {
		const char *rel, *sep;
		size_t tl, rl, sl, lo = 0, hi = nfiles;
		long found = -1;

		rust_trim(line, n, &tl);
		if (!tl)
			continue;
		sep = NULL;
		for (i = 0; i + 1 < n; i++)
			if (line[i] == ' ' && line[i + 1] == ' ') {
				sep = line + i;
				break;
			}
		if (!sep) {
			rc = gc_fail("checksum", "%s: bad CHECKSUMS line", pk->label);
			break;
		}
		sl = (size_t) (sep - line);
		rel = sep + 2;
		rl = n - sl - 2;
		while (lo < hi) {
			size_t mid = (lo + hi) / 2, ml = strlen(names[mid]);
			int c = memcmp(names[mid], rel, ml < rl ? ml : rl);

			if (!c)
				c = (ml > rl) - (ml < rl);
			if (!c) {
				found = (long) mid;
				break;
			}
			if (c < 0)
				lo = mid + 1;
			else
				hi = mid;
		}
		if (found < 0) {
			rc = gc_fail("checksum", "%s: CHECKSUMS lists a file the package does not hold",
				     pk->label);
		} else if (checked[found]) {
			rc = gc_fail("checksum", "%s: %s is listed twice in CHECKSUMS", pk->label,
				     names[found]);
		} else {
			const unsigned char *d = pk->sha[index[found]];
			int ok = sl == 64;

			for (i = 0; ok && i < 64; i++) {
				char c = line[i];

				if (c >= 'A' && c <= 'Z')
					c += 32;
				ok = c == hex[(d[i / 2] >> (i % 2 ? 0 : 4)) & 15];
			}
			if (!ok)
				rc = gc_fail("checksum", "%s: %s does not match its checksum",
					     pk->label, names[found]);
			checked[found] = 1;
		}
	}
	for (i = 0; !rc && i < nfiles; i++)
		if (!checked[i])
			rc = gc_fail("checksum", "%s: %s is not listed in CHECKSUMS", pk->label, names[i]);
	free(checked);
	free(index);
	free(names);
	return rc;
}

static int path_matches_unhosted_entry(const struct manifest *m, const char *entry)
{
	size_t i;

	if (!m || m->schema != 5 || !entry || !*entry)
		return 0;
	for (i = 0; i < m->nassets; i++) {
		const char *am;

		if (m->assets[i].download)
			continue;
		am = m->assets[i].mount ? m->assets[i].mount->str : "";
		if (m->assets[i].is_file) {
			if (!strcmp(entry, am))
				return 1;
		} else if (!am[0]) {
			return 1;
		} else {
			size_t al = strlen(am);

			if (!strncmp(entry, am, al) && entry[al] == '/')
				return 1;
		}
	}
	return 0;
}

static int check_manifest_assets_req(const struct manifest *m, const struct req *r)
{
	size_t i, j;

	if (m->schema < 4) {
		if (r->nassets > 0)
			return gc_fail("invalid", "assets were supplied for a non-split package");
		return 0;
	}
	if (m->schema == 4) {
		if (r->nassets != m->nassets)
			return gc_fail("invalid", "manifest.json declares %lu assets, but %lu were supplied",
				       (unsigned long) m->nassets, (unsigned long) r->nassets);
		for (i = 0; i < m->nassets; i++) {
			const char *mmount = m->assets[i].mount ? m->assets[i].mount->str : "";

			if (!jv_eq(m->assets[i].name, r->assets[i].name) ||
			    strcmp(mmount, r->assets[i].mount))
				return gc_fail("invalid", "asset %lu (%s) does not match manifest.json",
					       (unsigned long) i, r->assets[i].name);
			if (m->assets[i].size != r->assets[i].size ||
			    !jv_eq(m->assets[i].sha256, r->assets[i].sha))
				return gc_fail("checksum", "asset %s size or sha256 does not match manifest.json",
					       r->assets[i].name);
		}
		return 0;
	}
	/* Schema 5: request supplies only hosted (download=true) slots to install.
	 * Required hosted slots must be present; optional hosted slots may be omitted;
	 * download=false slots must not be supplied. */
	for (i = 0; i < r->nassets; i++) {
		const struct manifest_asset *ma = NULL;
		const char *mmount;

		for (j = 0; j < m->nassets; j++) {
			if (jv_eq(m->assets[j].name, r->assets[i].name)) {
				ma = &m->assets[j];
				break;
			}
		}
		if (!ma)
			return gc_fail("invalid", "asset %s is not declared in manifest.json",
				       r->assets[i].name);
		if (!ma->download)
			return gc_fail("invalid", "asset %s has download=false and cannot be installed from a .gzla",
				       r->assets[i].name);
		mmount = ma->mount ? ma->mount->str : "";
		if (strcmp(mmount, r->assets[i].mount))
			return gc_fail("invalid", "asset %s mount does not match manifest.json",
				       r->assets[i].name);
		if (ma->size != r->assets[i].size || !jv_eq(ma->sha256, r->assets[i].sha))
			return gc_fail("checksum", "asset %s size or sha256 does not match manifest.json",
				       r->assets[i].name);
	}
	for (j = 0; j < m->nassets; j++) {
		int found = 0;

		if (!m->assets[j].download || !m->assets[j].required)
			continue;
		for (i = 0; i < r->nassets; i++) {
			if (jv_eq(m->assets[j].name, r->assets[i].name)) {
				found = 1;
				break;
			}
		}
		if (!found)
			return gc_fail("invalid", "missing required hosted asset %s",
				       m->assets[j].name->str);
	}
	return 0;
}

/*
 * Pass one: everything unpack checks, before anything is written. Each
 * file is inflated and hashed; CHECKSUMS, manifest.json and the entry are
 * checked as unpack and install_staged check them once unpacked.
 */
static int scan_package(struct pkg *pk, struct manifest *m, struct scan *sc,
			uint64_t *prog_done, uint64_t *prog_total,
			unsigned long long extra_zip_bytes)
{
	unsigned long long total = 0, got, limit;
	struct grab sums = { NULL, 0, 0 }, mani = { NULL, 0, 0 };
	struct manifest strict;
	struct elf elf;
	char why[256];
	size_t i, ci, mi, ei;
	int musl, rc = -1;

	memset(sc, 0, sizeof(*sc));
	memset(&elf, 0, sizeof(elf));
	limit = m->schema >= 4 ? MAX_SPLIT_TOTAL_BYTES : MAX_TOTAL_BYTES;
	for (i = 0; i < pk->n; i++) {
		if (pk->e[i].size > limit - total)
			return gc_fail("invalid", "%s is larger than %s unpacked", pk->label,
				       m->schema >= 4 ? "4 GiB" : "8 GiB");
		total += pk->e[i].size;
		if (m->schema >= 4 && is_gizlet_path(pk->e[i].name))
			return gc_fail("invalid", "%s may not write to .gizlet/", pk->label);
	}
	ci = find_file(pk, CHECKSUMS, strlen(CHECKSUMS));
	if (ci == (size_t) -1)
		return gc_fail("invalid", "%s has no CHECKSUMS", pk->label);
	if (pk->e[ci].size > MAX_CHECKSUMS_BYTES)
		return gc_fail("invalid", "%s has a CHECKSUMS larger than 4 MiB", pk->label);
	mi = find_file(pk, MANIFEST, strlen(MANIFEST));
	ei = (m->entry && m->entry->len) ? find_file(pk, m->entry->str, m->entry->len) : (size_t) -1;
	musl = m->target->len >= 5 && !memcmp(m->target->str + m->target->len - 5, "-musl", 5);
	pk->sha = calloc(pk->n ? pk->n : 1, 32);
	if (!pk->sha) {
		fputs("gizlet-card: out of memory\n", stderr);
		exit(1);
	}
	for (total = 0, i = 0; i < pk->n; i++)
		if (!pk->e[i].dir)
			total += pk->e[i].size;
	*prog_total = *prog_done + 2 * total + extra_zip_bytes;
	sums.max = (size_t) pk->e[ci].size;
	sums.data = gc_xmalloc(sums.max + 1);
	mani.max = (size_t) pk->e[mi].size;
	mani.data = gc_xmalloc(mani.max + 1);
	for (i = 0; i < pk->n; i++) {
		struct hashing h;

		if (pk->e[i].dir)
			continue;
		memset(&h, 0, sizeof(h));
		sha256_init(&h.sha);
		h.done = prog_done;
		h.total = prog_total;
		h.label = pk->e[i].name;
		h.grab = i == ci ? &sums : i == mi ? &mani : NULL;
		if (i == ei && musl) {
			elf.size = pk->e[i].size;
			h.elf = &elf;
		}
		if (read_entry(pk, &pk->e[i], 1, hash_cb, &h, &got))
			goto out;
		if (got != pk->e[i].size) {
			gc_fail("checksum", "%s: %s has the wrong size", pk->label, pk->e[i].name);
			goto out;
		}
		sha256_final(&h.sha, pk->sha[i]);
		sc->files++;
		sc->bytes += pk->e[i].size;
		sc->blocks += fsx_blocks_for(pk->e[i].size);
	}
	if (verify_checksums(pk, (const char *) sums.data, sums.len))
		goto out;
	if (!rust_utf8_ok(mani.data, mani.len)) {
		gc_fail("invalid", "%s: manifest.json is not UTF-8", pk->label);
		goto out;
	}
	if (parse_manifest((const char *) mani.data, mani.len, &strict, why, sizeof(why))) {
		gc_fail("invalid", "%s: %s", pk->label, why);
		goto out;
	}
	manifest_free(m);
	*m = strict;
	ei = (m->entry && m->entry->len) ? find_file(pk, m->entry->str, m->entry->len) : (size_t) -1;
	if (m->rootfs && find_file(pk, m->rootfs->str, m->rootfs->len) == (size_t) -1) {
		gc_fail("invalid", "%s's root filesystem (rootfs) %s is not a file in the package",
			m->id->str, m->rootfs->str);
		goto out;
	}
	if (m->payload && find_file(pk, m->payload->str, m->payload->len) == (size_t) -1) {
		gc_fail("invalid", "%s's payload %s is not a file in the package",
			m->id->str, m->payload->str);
		goto out;
	}
	if (m->schema >= 4 && m->settings &&
	    find_file(pk, m->settings->str, m->settings->len) == (size_t) -1) {
		gc_fail("invalid", "%s's settings %s is not a file in the code package",
			m->id->str, m->settings->str);
		goto out;
	}
	/* Native binary entry (no runner) must always live in the code .gzl.
	 * For schema 4/5 with a runner and no payload, entry may live in a mounted .gzla
	 * or (schema 5) a download=false local slot mount. */
	if (m->entry && m->entry->len && !m->runtime && !m->payload &&
	    !(m->schema >= 4 && m->runner) && ei == (size_t) -1) {
		gc_fail("invalid", "%s has no entry file %s", pk->label, m->entry->str);
		goto out;
	}
	if (ei != (size_t) -1 && musl && elf_needs_loader(&elf)) {
		gc_fail("target", "%s is a dynamically linked musl program; musl packages must be static",
			m->id->str);
		goto out;
	}
	sc->dirs = count_dirs(pk);
	rc = 0;
out:
	free(elf.table);
	free(sums.data);
	free(mani.data);
	return rc;
}

/* ---- Schema 4 companion .gzla scanning, reuse and layout verification ---- */

static int parse_asset_json(const char *text, size_t len, const char *want_id,
			    const char *want_name, const char *want_mount,
			    char *why, size_t whylen)
{
	static const char *const fields[4] = { "schema", "id", "name", "mount" };
	const struct jv *f[4] = { NULL, NULL, NULL, NULL };
	struct jv *root;
	const char *mount;
	size_t i;

	root = json_parse(text, len, why, whylen);
	if (!root)
		return -1;
	if (root->type != JV_OBJ) {
		snprintf(why, whylen, "asset.json must be a JSON object");
		goto bad;
	}
	for (i = 0; i < root->n; i++) {
		const struct jv *key = root->keys[i], *v = root->items[i];
		int k, ok;

		if (!json_is_string(key)) {
			snprintf(why, whylen, "asset.json: invalid key");
			goto bad;
		}
		if (json_key_is(key, "version") || json_key_is(key, "target") ||
		    json_key_is(key, "tier")) {
			snprintf(why, whylen, "asset.json must not contain `%s`", key->str);
			goto bad;
		}
		for (k = 0; k < 4; k++)
			if (json_key_is(key, fields[k]))
				break;
		if (k == 4)
			continue;
		if (f[k]) {
			snprintf(why, whylen, "asset.json: duplicate field `%s`", fields[k]);
			goto bad;
		}
		f[k] = v;
		switch (k) {
		case 0:
			ok = v->type == JV_NUM && v->numkind == JN_U64;
			break;
		case 3:
			ok = opt_string(v);
			break;
		default:
			ok = json_is_string(v);
		}
		if (!ok) {
			snprintf(why, whylen, "asset.json: invalid type for `%s`", fields[k]);
			goto bad;
		}
	}
	if (!f[0] || f[0]->u != 1) {
		snprintf(why, whylen, "asset.json: schema must be 1");
		goto bad;
	}
	if (!f[1] || !jv_eq(f[1], want_id)) {
		snprintf(why, whylen, "asset.json: id does not match %s", want_id);
		goto bad;
	}
	if (!f[2] || !jv_eq(f[2], want_name)) {
		snprintf(why, whylen, "asset.json: name does not match %s", want_name);
		goto bad;
	}
	mount = (f[3] && f[3]->type == JV_STR) ? f[3]->str : "";
	if (!gc_asset_mount_ok(mount, strlen(mount)) || strcmp(mount, want_mount)) {
		snprintf(why, whylen, "asset.json: mount `%s` does not match `%s`", mount, want_mount);
		goto bad;
	}
	json_free(root);
	return 0;
bad:
	json_free(root);
	return -1;
}

static int is_asset_meta_file(const struct zentry *e)
{
	return !e->dir && (!strcmp(e->name, ASSET_META) || !strcmp(e->name, CHECKSUMS));
}

/* Pass one for a companion .gzla archive: validates entries, CHECKSUMS and asset.json. */
static int scan_asset(struct asset_pkg *ap, const char *app_id,
		      uint64_t *prog_done, uint64_t *prog_total)
{
	struct pkg *pk = &ap->pk;
	struct grab sums = { NULL, 0, 0 }, aj = { NULL, 0, 0 };
	unsigned long long total = 0, got;
	char why[256];
	size_t i, ci, ai;
	int rc = -1;

	for (i = 0; i < pk->n; i++) {
		char *mp;

		if (has_manifest_basename(pk->e[i].name))
			return gc_fail("invalid", "%s: asset pack may not contain manifest.json",
				       pk->label);
		if (is_gizlet_path(pk->e[i].name))
			return gc_fail("invalid", "%s: asset pack may not write to .gizlet/",
				       pk->label);
		mp = mount_join(ap->req->mount, pk->e[i].name);
		if (is_gizlet_path(mp)) {
			free(mp);
			return gc_fail("invalid", "%s: asset pack may not write to .gizlet/",
				       pk->label);
		}
		free(mp);
		if (pk->e[i].size > MAX_SPLIT_TOTAL_BYTES - total)
			return gc_fail("invalid", "%s is larger than 4 GiB unpacked", pk->label);
		total += pk->e[i].size;
	}
	ai = find_file(pk, ASSET_META, strlen(ASSET_META));
	if (ai == (size_t) -1)
		return gc_fail("invalid", "%s has no asset.json", pk->label);
	if (pk->e[ai].size > MAX_MANIFEST_BYTES)
		return gc_fail("invalid", "%s has an asset.json larger than 64 KiB", pk->label);
	ci = find_file(pk, CHECKSUMS, strlen(CHECKSUMS));
	if (ci == (size_t) -1)
		return gc_fail("invalid", "%s has no CHECKSUMS", pk->label);
	if (pk->e[ci].size > MAX_CHECKSUMS_BYTES)
		return gc_fail("invalid", "%s has a CHECKSUMS larger than 4 MiB", pk->label);
	pk->sha = calloc(pk->n ? pk->n : 1, 32);
	if (!pk->sha) {
		fputs("gizlet-card: out of memory\n", stderr);
		exit(1);
	}
	for (total = 0, i = 0; i < pk->n; i++)
		if (!pk->e[i].dir)
			total += pk->e[i].size;
	if (*prog_done + 2 * total > *prog_total)
		*prog_total = *prog_done + 2 * total;
	sums.max = (size_t) pk->e[ci].size;
	sums.data = gc_xmalloc(sums.max + 1);
	aj.max = (size_t) pk->e[ai].size;
	aj.data = gc_xmalloc(aj.max + 1);
	for (i = 0; i < pk->n; i++) {
		struct hashing h;

		if (pk->e[i].dir)
			continue;
		memset(&h, 0, sizeof(h));
		sha256_init(&h.sha);
		h.done = prog_done;
		h.total = prog_total;
		h.label = pk->e[i].name;
		h.grab = i == ci ? &sums : i == ai ? &aj : NULL;
		if (read_entry(pk, &pk->e[i], 1, hash_cb, &h, &got))
			goto out;
		if (got != pk->e[i].size) {
			gc_fail("checksum", "%s: %s has the wrong size", pk->label, pk->e[i].name);
			goto out;
		}
		sha256_final(&h.sha, pk->sha[i]);
	}
	if (verify_checksums(pk, (const char *) sums.data, sums.len))
		goto out;
	if (!rust_utf8_ok(aj.data, aj.len)) {
		gc_fail("invalid", "%s: asset.json is not UTF-8", pk->label);
		goto out;
	}
	if (parse_asset_json((const char *) aj.data, aj.len, app_id, ap->req->name,
			     ap->req->mount, why, sizeof(why))) {
		gc_fail("invalid", "%s: %s", pk->label, why);
		goto out;
	}
	sums.data[sums.len] = 0;
	ap->sums_data = (char *) sums.data;
	ap->sums_len = sums.len;
	sums.data = NULL;
	rc = 0;
out:
	free(sums.data);
	free(aj.data);
	return rc;
}

static int manifest_has_asset(const struct manifest *m, const struct req_asset *ra)
{
	size_t i;

	if (!m || m->schema < 4)
		return 0;
	for (i = 0; i < m->nassets; i++) {
		const char *mm = m->assets[i].mount ? m->assets[i].mount->str : "";

		if (m->assets[i].download && jv_eq(m->assets[i].name, ra->name) &&
		    !strcmp(mm, ra->mount) && m->assets[i].size == ra->size &&
		    jv_eq(m->assets[i].sha256, ra->sha))
			return 1;
	}
	return 0;
}

static int origin_has_asset(const struct origin *o, const struct req_asset *ra)
{
	size_t i;

	if (!o)
		return 0;
	for (i = 0; i < o->nassets; i++) {
		const char *om = o->assets[i].mount ? o->assets[i].mount->str : "";

		if (jv_eq(o->assets[i].name, ra->name) && !strcmp(om, ra->mount) &&
		    o->assets[i].size == ra->size && jv_eq(o->assets[i].sha256, ra->sha))
			return 1;
	}
	return 0;
}

/*
 * Verifies an installed asset on the card for zero-block-rewrite reuse.
 * Returns: 0 on success (populates ap->rfiles and ap->sums_data),
 *          1 when reuse is invalid (fills why; caller may fall back or fail),
 *         -2 on interruption or fatal filesystem error (gc_err set).
 */
static int try_reuse_asset(const struct req_asset *ra, ext2_ino_t old_app_ino,
			   const struct manifest *old_mf, const struct origins *origins,
			   const char *app_id, struct asset_pkg *ap,
			   uint64_t *prog_done, uint64_t *prog_total,
			   char *why, size_t whylen)
{
	ext2_ino_t giz_dir = 0, assets_dir = 0;
	char *cname = NULL, *sums_data = NULL;
	size_t sums_len = 0, pos = 0, n, i, cap = 0, nrfiles = 0;
	struct reused_file *rfiles = NULL;
	struct pathset seen = { NULL, 0, 0 };
	unsigned long long reused_bytes = 0;
	const char *line;
	int saw_asset_json = 0, rc;
	long oidx;

	if (!old_app_ino || !old_mf) {
		snprintf(why, whylen, "app is not installed");
		return 1;
	}
	if (!manifest_has_asset(old_mf, ra)) {
		snprintf(why, whylen, "installed manifest does not match asset %s", ra->name);
		return 1;
	}
	oidx = origins_find(origins, app_id);
	if (oidx >= 0 && !origin_has_asset(&origins->o[oidx], ra)) {
		snprintf(why, whylen, "installed origin does not match asset %s", ra->name);
		return 1;
	}
	if (subdir(old_app_ino, ".gizlet", &giz_dir))
		return -2;
	if (!giz_dir) {
		snprintf(why, whylen, "missing .gizlet directory");
		return 1;
	}
	if (subdir(giz_dir, "assets", &assets_dir))
		return -2;
	if (!assets_dir) {
		snprintf(why, whylen, "missing .gizlet/assets directory");
		return 1;
	}
	cname = concat3(ra->name, ".", CHECKSUMS);
	rc = read_text(assets_dir, cname, MAX_CHECKSUMS_BYTES, 1, &sums_data, &sums_len);
	free(cname);
	if (rc < 0)
		return -2;
	if (rc > 0) {
		snprintf(why, whylen, "missing or unreadable .gizlet/assets/%s.CHECKSUMS", ra->name);
		return 1;
	}

	/* Pass A: parse CHECKSUMS lines and stat every target file on the card. */
	while (next_line(sums_data, sums_len, &pos, &line, &n)) {
		const char *sep = NULL, *rel_p;
		size_t tl, sl, rl;
		char hexbuf[65], *rel = NULL, *mounted = NULL;
		unsigned char digest[32];
		ext2_ino_t fino;
		struct ext2_inode_large finode;
		unsigned long long fsize;

		rust_trim(line, n, &tl);
		if (!tl)
			continue;
		for (i = 0; i + 1 < n; i++)
			if (line[i] == ' ' && line[i + 1] == ' ') {
				sep = line + i;
				break;
			}
		if (!sep) {
			snprintf(why, whylen, "malformed CHECKSUMS line");
			goto invalid;
		}
		sl = (size_t) (sep - line);
		if (sl != 64) {
			snprintf(why, whylen, "bad sha256 length in CHECKSUMS");
			goto invalid;
		}
		memcpy(hexbuf, line, 64);
		hexbuf[64] = 0;
		if (parse_hex64(hexbuf, hexbuf, digest)) {
			snprintf(why, whylen, "invalid hex digest in CHECKSUMS");
			goto invalid;
		}
		rel_p = sep + 2;
		rl = n - sl - 2;
		if (!rl || memchr(rel_p, 0, rl)) {
			snprintf(why, whylen, "invalid path in CHECKSUMS");
			goto invalid;
		}
		rel = gc_xmalloc(rl + 1);
		memcpy(rel, rel_p, rl);
		rel[rl] = 0;
		if (zip_name_problem(rel) != NULL || has_manifest_basename(rel) ||
		    is_gizlet_path(rel) || !strcmp(rel, CHECKSUMS)) {
			free(rel);
			snprintf(why, whylen, "forbidden path in CHECKSUMS");
			goto invalid;
		}
		if (!pathset_insert(&seen, rust_lowercase(rel))) {
			free(rel);
			snprintf(why, whylen, "duplicate entry in CHECKSUMS");
			goto invalid;
		}
		if (!strcmp(rel, ASSET_META)) {
			saw_asset_json = 1;
			free(rel);
			continue;
		}
		mounted = mount_join(ra->mount, rel);
		if (is_gizlet_path(mounted)) {
			free(rel);
			free(mounted);
			snprintf(why, whylen, "forbidden mounted path in CHECKSUMS");
			goto invalid;
		}
		if (fsx_walk_from(old_app_ino, mounted, &fino)) {
			gc_clear_error();
			snprintf(why, whylen, "missing file %s", mounted);
			free(rel);
			free(mounted);
			goto invalid;
		}
		if (fsx_read_inode(fino, &finode)) {
			gc_clear_error();
			snprintf(why, whylen, "cannot read inode for %s", mounted);
			free(rel);
			free(mounted);
			goto invalid;
		}
		if (!LINUX_S_ISREG(finode.i_mode)) {
			snprintf(why, whylen, "%s is not a regular file", mounted);
			free(rel);
			free(mounted);
			goto invalid;
		}
		if (finode.i_links_count < 1 || finode.i_links_count >= EXT2_LINK_MAX) {
			snprintf(why, whylen, "%s link count %u exceeds limit",
				 mounted, (unsigned) finode.i_links_count);
			free(rel);
			free(mounted);
			goto invalid;
		}
		fsize = EXT2_I_SIZE(&finode);
		if (nrfiles >= MAX_COMBINED_ENTRIES || fsize > MAX_SPLIT_TOTAL_BYTES - reused_bytes) {
			snprintf(why, whylen, "reused asset exceeds size or entry limits");
			free(rel);
			free(mounted);
			goto invalid;
		}
		reused_bytes += fsize;
		if (nrfiles == cap) {
			cap = cap ? cap * 2 : 32;
			rfiles = realloc(rfiles, cap * sizeof(*rfiles));
			if (!rfiles) {
				fputs("gizlet-card: out of memory\n", stderr);
				exit(1);
			}
		}
		rfiles[nrfiles].rel = rel;
		rfiles[nrfiles].mounted = mounted;
		rfiles[nrfiles].ino = fino;
		rfiles[nrfiles].size = fsize;
		memcpy(rfiles[nrfiles].sha, digest, 32);
		nrfiles++;
	}
	if (!saw_asset_json) {
		snprintf(why, whylen, "CHECKSUMS does not list asset.json");
		goto invalid;
	}

	/* Pass B: verify every on-card file's SHA-256 via fsx_hash(). */
	if (*prog_done + reused_bytes > *prog_total)
		*prog_total = *prog_done + reused_bytes;
	for (i = 0; i < nrfiles; i++) {
		unsigned char actual[32];
		unsigned long long actual_size;

		if (fsx_hash(rfiles[i].ino, actual, &actual_size, prog_done, *prog_total,
			     rfiles[i].mounted)) {
			if (gc_err.code && !strcmp(gc_err.code, "interrupted")) {
				rc = -2;
				goto fail_out;
			}
			gc_clear_error();
			snprintf(why, whylen, "failed reading %s", rfiles[i].mounted);
			goto invalid;
		}
		if (actual_size != rfiles[i].size || memcmp(actual, rfiles[i].sha, 32)) {
			snprintf(why, whylen, "%s failed SHA-256 verification", rfiles[i].mounted);
			goto invalid;
		}
	}

	pathset_free(&seen);
	ap->sums_data = sums_data;
	ap->sums_len = sums_len;
	ap->rfiles = rfiles;
	ap->nrfiles = nrfiles;
	ap->reusing = 1;
	return 0;

invalid:
	rc = 1;
fail_out:
	pathset_free(&seen);
	free(sums_data);
	for (i = 0; i < nrfiles; i++) {
		free(rfiles[i].rel);
		free(rfiles[i].mounted);
	}
	free(rfiles);
	return rc;
}

static void add_dir_prefixes(struct pathset *da, struct pathset *dr, struct pathset *de,
			     const char *path, int include_self)
{
	const char *p;

	for (p = path; ; p++) {
		if (*p == '/' || (!*p && include_self)) {
			size_t len = (size_t) (p - path);

			if (len > 0) {
				char *sub = gc_xmalloc(len + 1);

				memcpy(sub, path, len);
				sub[len] = 0;
				pathset_insert(da, ascii_lower_str(sub));
				pathset_insert(dr, rust_lowercase(sub));
				pathset_insert(de, sub);
			}
		}
		if (!*p)
			break;
	}
}

/*
 * Global Schema 4 checks across code .gzl and all companion .gzla packs:
 * combined entry count <= 20,000, combined unpacked bytes <= 4 GiB,
 * pairwise path disjointness (file-file and file-dir, case-insensitive),
 * runner entry resolution, and exact space/file accounting.
 */
static int verify_split_layout(const struct pkg *pk, const struct manifest *m,
			       const struct asset_pkg *aps, size_t naps, struct scan *sc)
{
	struct pathset files_r = { NULL, 0, 0 }, files_a = { NULL, 0, 0 };
	struct pathset dirs_a = { NULL, 0, 0 }, dirs_r = { NULL, 0, 0 }, dirs_e = { NULL, 0, 0 };
	unsigned long long total_entries = pk->n, total_unpacked = 0;
	int entry_found = 0, rc = -1;
	size_t i, j;

	/* Combined limits: entries <= 20,000, unpacked <= 4 GiB. */
	for (i = 0; i < pk->n; i++) {
		if (!pk->e[i].dir) {
			if (pk->e[i].size > MAX_SPLIT_TOTAL_BYTES - total_unpacked) {
				gc_fail("invalid", "combined package is larger than 4 GiB unpacked");
				goto out;
			}
			total_unpacked += pk->e[i].size;
		}
	}
	for (i = 0; i < naps; i++) {
		unsigned long long aentries = aps[i].reusing ? aps[i].nrfiles + 2 : aps[i].pk.n;

		if (aentries > MAX_COMBINED_ENTRIES || total_entries > MAX_COMBINED_ENTRIES - aentries) {
			gc_fail("invalid", "combined package has more than %d entries",
				MAX_COMBINED_ENTRIES);
			goto out;
		}
		total_entries += aentries;
		if (aps[i].reusing) {
			if (aps[i].sums_len > MAX_SPLIT_TOTAL_BYTES - total_unpacked) {
				gc_fail("invalid", "combined package is larger than 4 GiB unpacked");
				goto out;
			}
			total_unpacked += aps[i].sums_len;
			for (j = 0; j < aps[i].nrfiles; j++) {
				if (aps[i].rfiles[j].size > MAX_SPLIT_TOTAL_BYTES - total_unpacked) {
					gc_fail("invalid", "combined package is larger than 4 GiB unpacked");
					goto out;
				}
				total_unpacked += aps[i].rfiles[j].size;
			}
		} else {
			for (j = 0; j < aps[i].pk.n; j++) {
				if (!aps[i].pk.e[j].dir) {
					if (aps[i].pk.e[j].size > MAX_SPLIT_TOTAL_BYTES - total_unpacked) {
						gc_fail("invalid", "combined package is larger than 4 GiB unpacked");
						goto out;
					}
					total_unpacked += aps[i].pk.e[j].size;
				}
			}
		}
	}

	/* Reserve .gizlet/assets when companion .gzla packs are unpacked. */
	if (naps > 0)
		add_dir_prefixes(&dirs_a, &dirs_r, &dirs_e, ".gizlet/assets", 1);

	/* Seed occupied sets with code .gzl entries. */
	for (i = 0; i < pk->n; i++) {
		const struct zentry *e = &pk->e[i];

		if (e->dir) {
			add_dir_prefixes(&dirs_a, &dirs_r, &dirs_e, e->name, 1);
		} else {
			if (!pathset_insert(&files_r, rust_lowercase(e->name))) {
				gc_fail("invalid", "path collision: \"%s\" appears twice", e->name);
				goto out;
			}
			pathset_insert(&files_a, ascii_lower_str(e->name));
			add_dir_prefixes(&dirs_a, &dirs_r, &dirs_e, e->name, 0);
			if (m->entry && jv_eq(m->entry, e->name))
				entry_found = 1;
		}
	}

	/* Add every mounted asset's files and folders, checking disjointness. */
	for (i = 0; i < naps; i++) {
		const struct asset_pkg *ap = &aps[i];

		if (ap->req->mount[0])
			add_dir_prefixes(&dirs_a, &dirs_r, &dirs_e, ap->req->mount, 1);
		if (ap->reusing) {
			for (j = 0; j < ap->nrfiles; j++) {
				const char *mp = ap->rfiles[j].mounted;

				if (!pathset_insert(&files_r, rust_lowercase(mp))) {
					gc_fail("invalid", "path collision across packages: \"%s\"", mp);
					goto out;
				}
				pathset_insert(&files_a, ascii_lower_str(mp));
				add_dir_prefixes(&dirs_a, &dirs_r, &dirs_e, mp, 0);
				if (m->entry && jv_eq(m->entry, mp))
					entry_found = 1;
				sc->files++;
				sc->bytes += ap->rfiles[j].size;
				/* Zero new data blocks for hard-linked reused files. */
			}
		} else {
			for (j = 0; j < ap->pk.n; j++) {
				const struct zentry *e = &ap->pk.e[j];
				char *mp;

				if (is_asset_meta_file(e))
					continue;
				mp = mount_join(ap->req->mount, e->name);
				if (e->dir) {
					add_dir_prefixes(&dirs_a, &dirs_r, &dirs_e, mp, 1);
				} else {
					if (!pathset_insert(&files_r, rust_lowercase(mp))) {
						gc_fail("invalid", "path collision across packages: \"%s\"", mp);
						free(mp);
						goto out;
					}
					pathset_insert(&files_a, ascii_lower_str(mp));
					add_dir_prefixes(&dirs_a, &dirs_r, &dirs_e, mp, 0);
					if (m->entry && jv_eq(m->entry, mp))
						entry_found = 1;
					sc->files++;
					sc->bytes += e->size;
					sc->blocks += fsx_blocks_for(e->size);
				}
				free(mp);
			}
		}
		/* .gizlet/assets/<name>.CHECKSUMS */
		sc->files++;
		sc->bytes += ap->sums_len;
		sc->blocks += fsx_blocks_for(ap->sums_len);
	}

	/* Check that no file is also a folder (case-insensitive). */
	for (i = 0; i < dirs_a.cap; i++) {
		if (dirs_a.slot[i] && pathset_has(&files_a, dirs_a.slot[i])) {
			gc_fail("invalid", "path collision: \"%s\" is both a file and a folder",
				dirs_a.slot[i]);
			goto out;
		}
	}
	for (i = 0; i < dirs_r.cap; i++) {
		if (dirs_r.slot[i] && pathset_has(&files_r, dirs_r.slot[i])) {
			gc_fail("invalid", "path collision: \"%s\" is both a file and a folder",
				dirs_r.slot[i]);
			goto out;
		}
	}

	/* Schema 5: verify download=false slots with non-empty mount do not collide
	 * with any file in the code .gzl or mounted .gzla packs. */
	if (m->schema == 5) {
		for (i = 0; i < m->nassets; i++) {
			const char *sm;

			if (m->assets[i].download)
				continue;
			sm = m->assets[i].mount ? m->assets[i].mount->str : "";
			if (!sm[0])
				continue;
			for (j = 0; j < files_r.cap; j++) {
				if (files_r.slot[j] && paths_overlap_ci(files_r.slot[j], sm)) {
					gc_fail("invalid",
						"path collision between \"%s\" and local asset mount \"%s\"",
						files_r.slot[j], sm);
					goto out;
				}
			}
			if (m->assets[i].is_file) {
				for (j = 0; j < dirs_r.cap; j++) {
					if (dirs_r.slot[j] && path_eq_or_under_ci(dirs_r.slot[j], sm)) {
						gc_fail("invalid",
							"path collision between folder \"%s\" and local file asset mount \"%s\"",
							dirs_r.slot[j], sm);
						goto out;
					}
				}
			}
		}
	}

	if (m->entry && m->entry->len && !m->runtime && !m->payload && m->runner && !entry_found) {
		if (!(m->schema == 5 && path_matches_unhosted_entry(m, m->entry->str))) {
			gc_fail("invalid", "%s has no entry file %s", pk->label, m->entry->str);
			goto out;
		}
	}
	sc->dirs = dirs_e.n;
	rc = 0;
out:
	pathset_free(&files_r);
	pathset_free(&files_a);
	pathset_free(&dirs_a);
	pathset_free(&dirs_r);
	pathset_free(&dirs_e);
	return rc;
}

/* ---- pass two: writing ---- */

struct zsrc {
	struct zstream *z;
};

static long long zsrc_read(void *priv, void *buf, size_t len)
{
	struct zsrc *s = priv;
	size_t got = 0;

	while (got < len) {
		long long n = zip_read(s->z, (char *) buf + got, len - got);

		if (n < 0)
			return -1;
		if (n == 0)
			break;
		got += (size_t) n;
	}
	return (long long) got;
}

/* create_dir_all inside the staging folder: every part of rel (but the
 * last with file), root's, readable by every app's user as the launcher
 * leaves package folders. */
static int make_dirs(ext2_ino_t root, const char *rel, int file, ext2_ino_t *out,
		     const char **base)
{
	char *copy = gc_strdup(rel), *part = copy, *slash;
	ext2_ino_t cur = root;
	int rc = 0;

	for (;;) {
		struct ext2_inode_large inode;
		ext2_ino_t next;
		int r;

		slash = strchr(part, '/');
		if (!slash && file)
			break;
		if (slash)
			*slash = 0;
		r = look(cur, part, &next, &inode);
		if (r < 0) {
			rc = -1;
			break;
		}
		if (r) {
			if (fsx_mkdir(cur, part, GC_PACKAGE_DIR_MODE, 0, &next)) {
				rc = -1;
				break;
			}
		} else if (!LINUX_S_ISDIR(inode.i_mode)) {
			rc = gc_fail("invalid", "%s is both a file and a folder", part);
			break;
		}
		cur = next;
		if (!slash)
			break;
		part = slash + 1;
	}
	*out = cur;
	if (base)
		*base = rel + (part - copy);
	free(copy);
	return rc;
}

static int unpack(struct pkg *pk, const struct manifest *m, ext2_ino_t stage,
		  uint64_t *prog_done, uint64_t prog_total)
{
	size_t i;

	for (i = 0; i < pk->n; i++) {
		const struct zentry *e = &pk->e[i];
		unsigned char sha[32];
		const char *base;
		struct zsrc s;
		ext2_ino_t parent, ino;
		int mode, rc;

		if (e->dir) {
			if (make_dirs(stage, e->name, 0, &parent, NULL))
				return -1;
			continue;
		}
		if (make_dirs(stage, e->name, 1, &parent, &base))
			return -1;
		mode = e->executable || (m->entry && jv_eq(m->entry, e->name)) ?
		       GC_PACKAGE_EXEC_MODE : GC_PACKAGE_FILE_MODE;
		s.z = zip_stream(&pk->src, e, 1);
		if (!s.z)
			return -1;
		rc = fsx_create(parent, base, mode, e->size, zsrc_read, &s, sha, prog_done,
				prog_total, e->name, 0, &ino);
		zip_close(s.z);
		if (rc)
			return -1;
		if (memcmp(sha, pk->sha[i], 32))
			return gc_fail("checksum", "%s: %s changed while it was copied", pk->label,
				       e->name);
	}
	return 0;
}

static int unpack_assets(struct asset_pkg *aps, size_t naps, const struct manifest *m,
			 ext2_ino_t stage, uint64_t *prog_done, uint64_t prog_total)
{
	ext2_ino_t meta_dir;
	size_t i, j;

	if (!naps)
		return 0;
	if (make_dirs(stage, ".gizlet/assets", 0, &meta_dir, NULL))
		return -1;
	for (i = 0; i < naps; i++) {
		struct asset_pkg *ap = &aps[i];
		char *cname;
		int rc;

		if (ap->req->mount[0]) {
			ext2_ino_t mdir;

			if (make_dirs(stage, ap->req->mount, 0, &mdir, NULL))
				return -1;
		}
		if (ap->reusing) {
			for (j = 0; j < ap->nrfiles; j++) {
				const char *base;
				ext2_ino_t parent;

				if (gc_check_stop())
					return -1;
				if (make_dirs(stage, ap->rfiles[j].mounted, 1, &parent, &base))
					return -1;
				if (fsx_hardlink(parent, base, ap->rfiles[j].ino, 0))
					return -1;
			}
		} else {
			for (j = 0; j < ap->pk.n; j++) {
				const struct zentry *e = &ap->pk.e[j];
				unsigned char sha[32];
				const char *base;
				struct zsrc s;
				ext2_ino_t parent, ino;
				char *mp;
				int mode;

				if (is_asset_meta_file(e))
					continue;
				mp = mount_join(ap->req->mount, e->name);
				if (e->dir) {
					rc = make_dirs(stage, mp, 0, &parent, NULL);
					free(mp);
					if (rc)
						return -1;
					continue;
				}
				if (make_dirs(stage, mp, 1, &parent, &base)) {
					free(mp);
					return -1;
				}
				mode = e->executable || (m->entry && jv_eq(m->entry, mp)) ?
				       GC_PACKAGE_EXEC_MODE : GC_PACKAGE_FILE_MODE;
				s.z = zip_stream(&ap->pk.src, e, 1);
				if (!s.z) {
					free(mp);
					return -1;
				}
				rc = fsx_create(parent, base, mode, e->size, zsrc_read, &s, sha,
						prog_done, prog_total, mp, 0, &ino);
				zip_close(s.z);
				if (rc) {
					free(mp);
					return -1;
				}
				if (memcmp(sha, ap->pk.sha[j], 32)) {
					gc_fail("checksum", "%s: %s changed while it was copied",
						ap->pk.label, e->name);
					free(mp);
					return -1;
				}
				free(mp);
			}
		}
		cname = concat3(ap->req->name, ".", CHECKSUMS);
		rc = fsx_write_buffer(meta_dir, cname, GC_PACKAGE_FILE_MODE,
				      ap->sums_data, ap->sums_len);
		free(cname);
		if (rc)
			return -1;
	}
	return 0;
}

/* The new manifest's mtime is the install stamp: with nanoseconds, and
 * never the one before, so Store recovery can tell the install landed. */
static int stamp_new(ext2_ino_t stage, const char *before)
{
	struct ext2_inode_large inode;
	ext2_ino_t ino;
	char stamp[48];
	long long sec;
	long nsec;

	if (look(stage, MANIFEST, &ino, &inode))
		return -1;
	fsx_inode_mtime_ns(&inode, &sec, &nsec);
	format_stamp(stamp, sizeof(stamp), sec, nsec);
	if (!before || strcmp(stamp, before))
		return 0;
	if (sec < 0)
		sec = 0;
	if (++nsec >= 1000000000L) {
		nsec = 0;
		sec++;
	}
	if (fsx_set_mtime_ns(ino, &sec, &nsec))
		return -1;
	format_stamp(stamp, sizeof(stamp), sec, nsec);
	if (!strcmp(stamp, before)) {
		/* No room for nanoseconds in this inode: a second later. */
		sec++;
		if (fsx_set_mtime_ns(ino, &sec, &nsec))
			return -1;
	}
	return 0;
}

/* A directory entry that grows from name a to name b needs this much more
 * room in its block. */
static unsigned grow(size_t a, size_t b)
{
	unsigned na = dirblk_need(a), nb = dirblk_need(b);

	return nb > na ? nb - na : 0;
}

/* Room for the files written as write_atomic writes them. */
static int check_atomic_room(ext2_ino_t dir, const char *name, unsigned extra)
{
	unsigned room;

	if (room_beside(dir, name, &room))
		return -1;
	if (!dir)
		return 0;
	{
		ext2_ino_t ino;
		int rc = look(dir, name, &ino, NULL);

		if (rc)
			return rc < 0 ? -1 : 0;
	}
	if (room < dirblk_need(tmp_len(name)) + extra)
		return gc_fail("unsupported",
			       "the directory block that holds %s is too full to replace it safely",
			       name);
	return 0;
}

/* services/<id>, or its backup: 1 when either is there. */
static int service_present(const struct dirs *d, const char *id)
{
	char *old = concat3(".old-", id, "");
	ext2_ino_t ino;
	int a = look(d->services, id, &ino, NULL);
	int b = a ? look(d->services, old, &ino, NULL) : 0;

	free(old);
	if (a < 0 || b < 0)
		return -1;
	return !a || !b;
}

static void cleanup(ext2_ino_t pkg_dir, ext2_ino_t store, int staged, int pending)
{
	struct gc_error saved = gc_err;
	ext2_ino_t ino;

	gc_clear_error();
	if (staged && pkg_dir && !look(pkg_dir, STAGING, &ino, NULL))
		fsx_remove(pkg_dir, STAGING);
	gc_clear_error();
	if (pending && store && !look(store, "pending.json", &ino, NULL))
		fsx_remove(store, "pending.json");
	gc_clear_error();
	card_flush();
	gc_err = saved;
}

static int install(const cJSON *args, cJSON **result)
{
	struct req r;
	struct dirs d;
	struct pkg pk;
	struct asset_pkg aps[MAX_ASSETS];
	struct scan sc;
	struct manifest m, old;
	struct store_state st;
	struct origin neworigin, old_rt_origin;
	struct ext2_inode_large inode;
	struct sbuf b = { NULL, 0, 0 };
	char before[48], *old_name = NULL, *profile = NULL, *target = NULL, *tier = NULL;
	ext2_ino_t ino, old_app_ino = 0, pkg_dir = 0, other_dir = 0, stage, pdir = 0, sdir = 0;
	int is_rt = 0, installed = 0, has_old = 0, backup = 0, had_old_rt_origin = 0;
	int recorded, staged = 0, pending = 0, starred = 0, rc = -1;
	unsigned long long needed, extra_zip_bytes = 0, write_bytes = 0;
	uint64_t prog_done = 0, prog_total = 0;
	long long free_bytes;
	size_t idlen, i, j;
	blk64_t blk;

	memset(&pk, 0, sizeof(pk));
	memset(aps, 0, sizeof(aps));
	memset(&m, 0, sizeof(m));
	memset(&old, 0, sizeof(old));
	memset(&st, 0, sizeof(st));
	memset(&neworigin, 0, sizeof(neworigin));
	memset(&old_rt_origin, 0, sizeof(old_rt_origin));
	before[0] = 0;
	if (parse_install(args, &r))
		return -1;
	idlen = strlen(r.app);
	if (card_open() || card_can_write() || open_dirs(&d))
		return -1;

	for (i = 0; i < r.nassets; i++)
		if (!r.assets[i].reuse)
			extra_zip_bytes += r.assets[i].size * 3;
	prog_total = r.size * 3 + extra_zip_bytes;

	/* 1. the source's size and SHA-256 */
	if (open_archive(&d, r.src, r.inbox, r.size, r.digest, &pk, &prog_done, &prog_total))
		goto out;
	/* 2, 3. the zip and the manifest */
	if (zip_entries(&pk.src, &pk.e, &pk.n) || package_manifest(&pk, &m))
		goto out;
	if (!jv_eq(m.id, r.app)) {
		gc_fail("invalid", "the package holds %s, not %s", m.id->str, r.app);
		goto out;
	}
	if (m.service) {
		gc_fail("unsupported", "%s is a service; services are installed through the inbox",
			r.app);
		goto out;
	}
	is_rt = m.runtime;
	{
		ext2_ino_t dev = d.device;
		cJSON *info;
		int present;

		info = fsx_read_json(dev, "info.json", &present);
		gc_clear_error();
		target = gc_strdup(cJSON_IsString(cJSON_GetArrayItem(
				cJSON_GetObjectItemCaseSensitive(info, "targets"), 0)) ?
			cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(info, "targets"), 0)->valuestring :
			DEFAULT_TARGET);
		tier = gc_strdup(cJSON_IsString(cJSON_GetObjectItemCaseSensitive(info, "tier")) ?
			cJSON_GetObjectItemCaseSensitive(info, "tier")->valuestring : DEFAULT_TIER);
		cJSON_Delete(info);
	}
	if (!runs_here(m.target->str, m.target->len, target)) {
		gc_fail("target", "%s is built for %s; this card's handheld runs %s", r.app,
			m.target->str, target);
		goto out;
	}
	if (jv_eq(m.tier, "full") && strcmp(tier, "full")) {
		gc_fail("tier", "%s needs a full-tier device; this one is %s", r.app, tier);
		goto out;
	}
	if (check_manifest_assets_req(&m, &r))
		goto out;
	if (scan_package(&pk, &m, &sc, &prog_done, &prog_total, extra_zip_bytes))
		goto out;
	if (check_manifest_assets_req(&m, &r))
		goto out;

	/* 4. cross-kind conflicts and what is installed once recovery runs */
	old_name = concat3(".old-", r.app, "");
	switch (service_present(&d, r.app)) {
	case 0:
		break;
	case 1:
		gc_fail("invalid", "%s is installed as a service; uninstall it first", r.app);
		/* fall through */
	default:
		goto out;
	}
	other_dir = is_rt ? d.apps : d.runtimes;
	switch (pkg_entry(other_dir, r.app, &ino, &inode, &backup)) {
	case 1:
		break;
	case 0:
		gc_fail("invalid", "%s is installed as %s; uninstall it first", r.app,
			is_rt ? "an app" : "a runtime");
		/* fall through */
	default:
		goto out;
	}
	pkg_dir = is_rt ? d.runtimes : d.apps;
	switch (pkg_entry(pkg_dir, r.app, &ino, &inode, &backup)) {
	case 1:
		break;
	case 0:
		if (!LINUX_S_ISDIR(inode.i_mode)) {
			gc_fail("invalid", "device/packages/%s/%s is not a folder",
				is_rt ? "runtimes" : "apps", r.app);
			goto out;
		}
		has_old = 1;
		old_app_ino = ino;
		{
			int l = load_app(ino, r.app, &old, before);

			if (l < 0)
				goto out;
			installed = !l;
			if (!installed)
				before[0] = 0;
		}
		if (installed && old.service) {
			gc_fail("invalid", "%s is installed as a service; uninstall it first", r.app);
			goto out;
		}
		if (installed && old.runtime != is_rt) {
			gc_fail("invalid", "%s is installed as %s; uninstall it first", r.app,
				old.runtime ? "a runtime" : "an app");
			goto out;
		}
		if (is_rt) {
			int lo = load_runtime_origin_dir(ino, &old_rt_origin);

			if (lo < 0)
				goto out;
			had_old_rt_origin = !lo;
		}
		break;
	default:
		goto out;
	}
	if (store_state(&d, &st))
		goto out;

	/* 4b. Schema 4/5 companion assets: verify reuse on card or scan .gzla archives. */
	if (m.schema >= 4) {
		for (i = 0; i < r.nassets; i++) {
			aps[i].req = &r.assets[i];
			if (r.assets[i].reuse) {
				char why[256];
				int rrc = try_reuse_asset(&r.assets[i],
							  has_old && installed ? old_app_ino : 0,
							  installed ? &old : NULL, &st.origins,
							  r.app, &aps[i], &prog_done, &prog_total,
							  why, sizeof(why));

				if (rrc == -2)
					goto out;
				if (rrc == 1) {
					if (!r.assets[i].src && !r.assets[i].inbox) {
						gc_fail("reuse_invalid", "cannot reuse asset %s: %s",
							r.assets[i].name, why);
						goto out;
					}
					gc_clear_error();
					aps[i].reusing = 0;
				}
			}
			if (!aps[i].reusing) {
				if (open_archive(&d, r.assets[i].src, r.assets[i].inbox,
						 r.assets[i].size, r.assets[i].digest,
						 &aps[i].pk, &prog_done, &prog_total))
					goto out;
				if (zip_entries(&aps[i].pk.src, &aps[i].pk.e, &aps[i].pk.n))
					goto out;
				if (scan_asset(&aps[i], r.app, &prog_done, &prog_total))
					goto out;
			}
		}
		if (verify_split_layout(&pk, &m, aps, r.nassets, &sc))
			goto out;
	}

	/* 5. The origin. An install replaces the package with its ID whatever it
	 * came from (another repository, a renamed one or a file), as the
	 * handheld's installer does since Gizlet OS 0.6.4: every profile keeps
	 * its saves, and the new origin replaces the old record. */
	if (r.has_origin) {
		const struct origin *prev = NULL;

		neworigin.repo = json_new_string(r.repo);
		if (is_rt) {
			if (had_old_rt_origin && jv_eq(old_rt_origin.repo, r.repo))
				prev = &old_rt_origin;
		} else {
			long idx = origins_find(&st.origins, r.app);

			if (idx >= 0 && jv_eq(st.origins.o[idx].repo, r.repo))
				prev = &st.origins.o[idx];
		}
		if (r.has_category)
			neworigin.category = r.category ? json_new_string(r.category) : NULL;
		else if (prev && prev->category)
			neworigin.category = json_copy(prev->category);
		neworigin.other = prev ? json_copy(prev->other) : json_new_object(1);
		neworigin.has_rid = r.has_rid;
		neworigin.rid = r.rid;
		neworigin.version = json_new_stringn(m.version->str, m.version->len);
		if (r.tag) {
			neworigin.tag = json_new_string(r.tag);
		} else {
			char *tag = gc_xmalloc(m.version->len + 2);

			tag[0] = 'v';
			memcpy(tag + 1, m.version->str, m.version->len);
			neworigin.tag = json_new_stringn(tag, m.version->len + 1);
			free(tag);
		}
		neworigin.sha256 = json_new_string(r.sha);
		neworigin.dev = r.dev;
		if (m.schema >= 4 && r.nassets > 0) {
			size_t k = 0;

			neworigin.assets = gc_xmalloc(r.nassets * sizeof(*neworigin.assets));
			/* Store installed hosted assets in manifest.json declaration order. */
			for (j = 0; j < m.nassets; j++) {
				for (i = 0; i < r.nassets; i++) {
					if (jv_eq(m.assets[j].name, r.assets[i].name)) {
						neworigin.assets[k].name = json_new_string(r.assets[i].name);
						neworigin.assets[k].mount = json_new_string(r.assets[i].mount);
						neworigin.assets[k].size = r.assets[i].size;
						neworigin.assets[k].sha256 = json_new_string(r.assets[i].sha);
						k++;
						break;
					}
				}
			}
			neworigin.nassets = k;
		}
	}
	recorded = r.has_origin || (is_rt ? had_old_rt_origin : origins_find(&st.origins, r.app) >= 0);

	/* 6. space, with the old version still there */
	needed = sc.blocks + sc.dirs + 2 + (sc.files + sc.dirs) * 64 / FS->blocksize + 16;
	free_bytes = card_free_bytes();
	if ((long long) (needed * FS->blocksize) > free_bytes) {
		gc_fail_space((long long) (needed * FS->blocksize), free_bytes);
		goto out;
	}
	/* Renames and replacements that must each be one block write. */
	if (has_old && !backup) {
		unsigned room;

		if (room_beside(pkg_dir, r.app, &room))
			goto out;
		if (room < grow(idlen, idlen + 5)) {
			gc_fail("unsupported",
				"the directory block that holds %s is too full to replace it safely", r.app);
			goto out;
		}
	}
	if ((!is_rt && recorded) || st.commit) {
		if (check_atomic_room(d.store, "origins.json", dirblk_need(strlen("pending.json"))))
			goto out;
	}
	if (st.rt_commit && st.rt_has_origin && d.runtimes) {
		ext2_ino_t rdir;
		int lr = look(d.runtimes, st.rt_id->str, &rdir, NULL);

		if (lr < 0 || (!lr && check_atomic_room(rdir, "origin.json", 0)))
			goto out;
	}
	if (!is_rt && r.favorite) {
		if (stars_dir(&d, &profile, &pdir, &sdir) || (sdir && check_atomic_room(sdir, "inbox-stars", 0)))
			goto out;
	}

	/* Writes */
	if (card_begin_write())
		goto out;
	/* 7. recovery */
	if (recover(&d, &st))
		goto fail;
	/* 8. pending.json, in device/store */
	if (!d.store && fsx_mkdir(d.device, "store", 0700, 0, &d.store))
		goto fail;
	pending_text(r.app, r.has_origin ? &neworigin : NULL, installed ? before : NULL, is_rt, &b);
	pending = 1;
	if (fsx_write_atomic(d.store, "pending.json", b.s, b.len))
		goto fail;
	/* 9. unpacking into the staging folder, its entry placed where it can
	 * be renamed to <id> in one write */
	if (!d.packages && fsx_mkdir(d.device, "packages", GC_PACKAGES_MODE, 0, &d.packages))
		goto fail;
	if (is_rt) {
		if (!d.runtimes && fsx_mkdir(d.packages, "runtimes", GC_PACKAGES_MODE, 0, &d.runtimes))
			goto fail;
		pkg_dir = d.runtimes;
	} else {
		if (!d.apps && fsx_mkdir(d.packages, "apps", GC_PACKAGES_MODE, 0, &d.apps))
			goto fail;
		pkg_dir = d.apps;
	}
	if (dirblk_unindex(pkg_dir))
		goto fail;
	if (dirblk_pick(pkg_dir, dirblk_need(idlen > strlen(STAGING) ? idlen : strlen(STAGING)) +
			grow(idlen, idlen + 5), &blk))
		goto fail;
	staged = 1;
	if (fsx_mkdir_at(pkg_dir, STAGING, GC_PACKAGE_DIR_MODE, 0, &stage, blk))
		goto fail;
	for (i = 0; i < pk.n; i++)
		if (!pk.e[i].dir)
			write_bytes += pk.e[i].size;
	if (m.schema >= 4) {
		for (i = 0; i < r.nassets; i++) {
			if (aps[i].reusing)
				continue;
			for (j = 0; j < aps[i].pk.n; j++)
				if (!aps[i].pk.e[j].dir && !is_asset_meta_file(&aps[i].pk.e[j]))
					write_bytes += aps[i].pk.e[j].size;
		}
	}
	prog_total = prog_done + write_bytes;
	if (unpack(&pk, &m, stage, &prog_done, prog_total) ||
	    unpack_assets(aps, m.schema >= 4 ? r.nassets : 0, &m, stage, &prog_done, prog_total) ||
	    stamp_new(stage, installed ? before : NULL))
		goto fail;
	/* 10. into place */
	if (has_old && fsx_rename(pkg_dir, r.app, old_name))
		goto fail;
	if (fsx_rename(pkg_dir, STAGING, r.app)) {
		struct gc_error saved = gc_err;

		gc_clear_error();
		if (has_old)
			fsx_rename(pkg_dir, old_name, r.app);
		gc_err = saved;
		goto fail;
	}
	staged = 0;
	if (has_old && fsx_remove(pkg_dir, old_name))
		goto flush;
	/* 11. its origin, then pending.json goes */
	if (is_rt) {
		if (recorded && write_runtime_origin(pkg_dir, r.app, r.has_origin, &neworigin))
			goto flush;
	} else {
		if (r.has_origin) {
			struct origin copy;

			origin_copy(&copy, &neworigin);
			origins_put(&st.origins, json_new_string(r.app), &copy);
		} else {
			origins_remove(&st.origins, r.app);
		}
		if (recorded && write_origins(&d, &st.origins))
			goto flush;
	}
	pending = 0;
	if (fsx_remove(d.store, "pending.json"))
		goto flush;
	/* 12. the star */
	if (!is_rt && r.favorite) {
		ext2_ino_t dir = profile ? sdir : d.device;

		if (profile && !dir && pdir && fsx_mkdir(pdir, "launcher", 0700, 0, &dir))
			dir = 0;
		if (dir && !star(dir, r.app))
			starred = 1;
		gc_clear_error();
	}
	if (card_flush())
		goto out;
	*result = cJSON_CreateObject();
	cJSON_AddStringToObject(*result, "id", r.app);
	cJSON_AddStringToObject(*result, "version", m.version->str);
	cJSON_AddItemToObject(*result, "files", gc_num((long long) sc.files));
	cJSON_AddItemToObject(*result, "bytes", gc_num((long long) sc.bytes));
	if (installed)
		cJSON_AddStringToObject(*result, "replaced", old.version->str);
	else
		cJSON_AddNullToObject(*result, "replaced");
	cJSON_AddBoolToObject(*result, "starred", starred);
	rc = 0;
	goto out;
fail:
	cleanup(pkg_dir, d.store, staged, pending);
	goto out;
flush:
	{
		struct gc_error saved = gc_err;

		gc_clear_error();
		card_flush();
		gc_err = saved;
	}
out:
	sbuf_free(&b);
	free(old_name);
	free(profile);
	free(target);
	free(tier);
	origin_free(&neworigin);
	origin_free(&old_rt_origin);
	store_state_free(&st);
	manifest_free(&m);
	manifest_free(&old);
	for (i = 0; i < MAX_ASSETS; i++)
		asset_pkg_close(&aps[i]);
	pkg_close(&pk);
	return rc;
}

int op_install(const cJSON *args, cJSON **result)
{
	return install(args, result);
}

/* ---- uninstall and runtime refcount GC ---- */

struct pkg_node {
	char *id;
	char *origin_repo;
	struct manifest m;
};

static void free_pkg_nodes(struct pkg_node *nodes, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++) {
		free(nodes[i].id);
		free(nodes[i].origin_repo);
		manifest_free(&nodes[i].m);
	}
	free(nodes);
}

static int cmp_cstr(const void *a, const void *b)
{
	return strcmp(*(const char *const *) a, *(const char *const *) b);
}

static int scan_pkg_nodes(ext2_ino_t dir, int expect_service, int expect_runtime,
			  int read_origin, int allow_backup, struct pkg_node **out,
			  size_t *count)
{
	struct fsx_entry *e;
	struct pkg_node *nodes = NULL;
	size_t n, i, cap = 0, used = 0;

	*out = NULL;
	*count = 0;
	if (!dir)
		return 0;
	if (fsx_list(dir, &e, &n))
		return -1;
	for (i = 0; i < n; i++) {
		const char *id = e[i].name;
		ext2_ino_t ino = e[i].ino;
		struct ext2_inode_large inode;
		struct manifest m;
		char stamp[48];
		int rc;

		if (!strncmp(id, ".old-", 5) && allow_backup) {
			ext2_ino_t live;

			id += 5;
			if (!app_id_ok(id, strlen(id)))
				continue;
			rc = look(dir, id, &live, NULL);
			if (rc < 0)
				goto err;
			if (!rc)
				continue;
		} else if (!app_id_ok(id, strlen(id))) {
			continue;
		}
		if (fsx_read_inode(ino, &inode))
			goto err;
		if (!LINUX_S_ISDIR(inode.i_mode))
			continue;
		rc = load_app(ino, id, &m, stamp);
		if (rc < 0)
			goto err;
		if (rc)
			continue;
		if (m.service != expect_service || m.runtime != expect_runtime) {
			manifest_free(&m);
			continue;
		}
		if (used == cap) {
			cap = cap ? cap * 2 : 8;
			nodes = realloc(nodes, cap * sizeof(*nodes));
			if (!nodes) {
				fputs("gizlet-card: out of memory\n", stderr);
				exit(1);
			}
		}
		nodes[used].id = gc_strdup(id);
		nodes[used].origin_repo = NULL;
		nodes[used].m = m;
		if (read_origin) {
			struct origin o;
			int lo = load_runtime_origin_dir(ino, &o);

			if (lo < 0) {
				used++;
				goto err;
			}
			if (!lo) {
				nodes[used].origin_repo = gc_strdup(o.repo->str);
				origin_free(&o);
			}
		}
		used++;
	}
	fsx_free_list(e, n);
	*out = nodes;
	*count = used;
	return 0;
err:
	fsx_free_list(e, n);
	free_pkg_nodes(nodes, used);
	return -1;
}

static int rt_matches_spec(const struct pkg_node *rt, const struct jv *spec)
{
	if (!spec || spec->type != JV_STR)
		return 0;
	if (!strcmp(rt->id, spec->str))
		return 1;
	return rt->origin_repo && rust_eq_ignore_ascii_case(rt->origin_repo, spec->str);
}

static void mark_from_manifest(const struct manifest *m, const struct pkg_node *rts,
			       size_t nrt, unsigned char *seen, size_t *queue, size_t *qlen)
{
	size_t i, j;

	if (m->runner) {
		for (j = 0; j < nrt; j++)
			if (!seen[j] && rt_matches_spec(&rts[j], m->runner)) {
				seen[j] = 1;
				queue[(*qlen)++] = j;
			}
	}
	if (m->runtimes) {
		for (i = 0; i < m->runtimes->n; i++)
			for (j = 0; j < nrt; j++)
				if (!seen[j] && rt_matches_spec(&rts[j], m->runtimes->items[i])) {
					seen[j] = 1;
					queue[(*qlen)++] = j;
				}
	}
}

static void expand_rt_queue(const struct pkg_node *rts, size_t nrt, unsigned char *seen,
			    size_t *queue, size_t *qlen)
{
	size_t head = 0;

	while (head < *qlen) {
		size_t idx = queue[head++];

		mark_from_manifest(&rts[idx].m, rts, nrt, seen, queue, qlen);
	}
}

/* Returns sorted unique consumer IDs referencing `rt_id` directly or transitively. */
static int runtime_dependents(const struct dirs *d, const char *rt_id,
			      char ***deps_out, size_t *count_out)
{
	struct pkg_node *apps = NULL, *svcs = NULL, *rts = NULL;
	size_t napps = 0, nsvcs = 0, nrts = 0, target = (size_t) -1, i;
	unsigned char *seen = NULL;
	size_t *queue = NULL;
	char **deps = NULL;
	size_t ndeps = 0, cap = 0;
	int rc = -1;

	*deps_out = NULL;
	*count_out = 0;
	if (!d->runtimes)
		return 0;
	if (scan_pkg_nodes(d->runtimes, 0, 1, 1, 1, &rts, &nrts) ||
	    scan_pkg_nodes(d->apps, 0, 0, 0, 1, &apps, &napps) ||
	    scan_pkg_nodes(d->services, 1, 0, 0, 0, &svcs, &nsvcs))
		goto out;
	for (i = 0; i < nrts; i++)
		if (!strcmp(rts[i].id, rt_id)) {
			target = i;
			break;
		}
	if (target == (size_t) -1) {
		rc = 0;
		goto out;
	}
	seen = gc_xmalloc(nrts);
	queue = gc_xmalloc(nrts * sizeof(*queue));
	for (i = 0; i < napps + nsvcs; i++) {
		const struct pkg_node *pkg = i < napps ? &apps[i] : &svcs[i - napps];
		size_t qlen = 0;

		memset(seen, 0, nrts);
		mark_from_manifest(&pkg->m, rts, nrts, seen, queue, &qlen);
		expand_rt_queue(rts, nrts, seen, queue, &qlen);
		if (seen[target]) {
			if (ndeps == cap) {
				cap = cap ? cap * 2 : 8;
				deps = realloc(deps, cap * sizeof(*deps));
				if (!deps) {
					fputs("gizlet-card: out of memory\n", stderr);
					exit(1);
				}
			}
			deps[ndeps++] = gc_strdup(pkg->id);
		}
	}
	if (ndeps > 1)
		qsort(deps, ndeps, sizeof(*deps), cmp_cstr);
	*deps_out = deps;
	*count_out = ndeps;
	rc = 0;
out:
	free(seen);
	free(queue);
	free_pkg_nodes(apps, napps);
	free_pkg_nodes(svcs, nsvcs);
	free_pkg_nodes(rts, nrts);
	return rc;
}

/* Removes unreferenced runtimes under device/packages/runtimes/. */
static int gc_runtimes(const struct dirs *d, char ***removed_out, size_t *count_out)
{
	struct pkg_node *apps = NULL, *svcs = NULL, *rts = NULL;
	size_t napps = 0, nsvcs = 0, nrts = 0, i, qlen = 0, nrm = 0;
	unsigned char *seen = NULL;
	size_t *queue = NULL;
	char **removed = NULL;
	int rc = -1;

	*removed_out = NULL;
	*count_out = 0;
	if (!d->runtimes)
		return 0;
	if (scan_pkg_nodes(d->runtimes, 0, 1, 1, 0, &rts, &nrts))
		goto out;
	if (!nrts) {
		rc = 0;
		goto out;
	}
	if (scan_pkg_nodes(d->apps, 0, 0, 0, 0, &apps, &napps) ||
	    scan_pkg_nodes(d->services, 1, 0, 0, 0, &svcs, &nsvcs))
		goto out;
	seen = calloc(nrts, 1);
	queue = gc_xmalloc(nrts * sizeof(*queue));
	removed = gc_xmalloc(nrts * sizeof(*removed));
	if (!seen) {
		fputs("gizlet-card: out of memory\n", stderr);
		exit(1);
	}
	for (i = 0; i < napps + nsvcs; i++) {
		const struct pkg_node *pkg = i < napps ? &apps[i] : &svcs[i - napps];

		mark_from_manifest(&pkg->m, rts, nrts, seen, queue, &qlen);
	}
	expand_rt_queue(rts, nrts, seen, queue, &qlen);
	for (i = 0; i < nrts; i++) {
		size_t idlen = strlen(rts[i].id);
		char *trash;
		unsigned room;

		if (seen[i])
			continue;
		trash = concat3(".remove-", rts[i].id, TRASH_SUFFIX);
		if (room_beside(d->runtimes, rts[i].id, &room)) {
			free(trash);
			goto out;
		}
		if (room < grow(idlen, strlen(trash))) {
			free(trash);
			continue;
		}
		if (fsx_rename(d->runtimes, rts[i].id, trash) || fsx_remove(d->runtimes, trash)) {
			free(trash);
			goto out;
		}
		free(trash);
		removed[nrm++] = gc_strdup(rts[i].id);
	}
	if (nrm > 1)
		qsort(removed, nrm, sizeof(*removed), cmp_cstr);
	*removed_out = removed;
	*count_out = nrm;
	removed = NULL;
	rc = 0;
out:
	if (removed) {
		for (i = 0; i < nrm; i++)
			free(removed[i]);
		free(removed);
	}
	free(seen);
	free(queue);
	free_pkg_nodes(apps, napps);
	free_pkg_nodes(svcs, nsvcs);
	free_pkg_nodes(rts, nrts);
	return rc;
}

int op_uninstall(const cJSON *args, cJSON **result)
{
	struct ext2_inode_large inode;
	struct store_state st;
	struct manifest m;
	struct dirs d;
	const cJSON *kind_arg;
	char stamp[48], *old_name = NULL, *trash = NULL;
	const char *app, *want_kind = NULL;
	char **gc_list = NULL, **deps = NULL;
	size_t gc_count = 0, dep_count = 0, idlen, i;
	ext2_ino_t ino, target_dir = 0;
	int is_rt = 0, backup = 0, app_rc, rt_rc, svc_rc, rc = -1;
	unsigned room;

	if (app_arg(args, &app))
		return -1;
	kind_arg = cJSON_GetObjectItemCaseSensitive(args, "kind");
	if (kind_arg && !cJSON_IsNull(kind_arg)) {
		want_kind = cJSON_GetStringValue(kind_arg);
		if (!want_kind ||
		    (strcmp(want_kind, "app") && strcmp(want_kind, "runtime") &&
		     strcmp(want_kind, "service")))
			return gc_fail("invalid", "kind must be app, service, or runtime");
		if (!strcmp(want_kind, "service"))
			return gc_fail("unsupported", "%s is a service; services are uninstalled through the inbox", app);
	}
	idlen = strlen(app);
	if (card_open() || card_can_write() || open_dirs(&d))
		return -1;
	app_rc = pkg_entry(d.apps, app, &ino, &inode, &backup);
	if (app_rc < 0)
		return -1;
	if (!app_rc) {
		if (want_kind && strcmp(want_kind, "app"))
			return gc_fail("invalid", "%s is an app, not a %s", app, want_kind);
		if (!LINUX_S_ISDIR(inode.i_mode))
			return gc_fail("invalid", "device/packages/apps/%s is not a folder", app);
		target_dir = d.apps;
	} else {
		svc_rc = service_present(&d, app);
		if (svc_rc < 0)
			return -1;
		if (svc_rc)
			return gc_fail("unsupported", "%s is a service; services are uninstalled through the inbox", app);
		rt_rc = pkg_entry(d.runtimes, app, &ino, &inode, &backup);
		if (rt_rc < 0)
			return -1;
		if (rt_rc) {
			*result = cJSON_CreateObject();
			cJSON_AddBoolToObject(*result, "removed", 0);
			return 0;
		}
		if (want_kind && strcmp(want_kind, "runtime"))
			return gc_fail("invalid", "%s is a runtime, not an %s", app, want_kind);
		if (!LINUX_S_ISDIR(inode.i_mode))
			return gc_fail("invalid", "device/packages/runtimes/%s is not a folder", app);
		is_rt = 1;
		target_dir = d.runtimes;
	}
	rc = load_app(ino, app, &m, stamp);
	if (rc < 0)
		return -1;
	if (rc)
		return gc_fail("invalid", "%s is installed, but its manifest does not load; the handheld cannot remove it either",
			       app);
	manifest_free(&m);
	memset(&st, 0, sizeof(st));
	rc = -1;
	old_name = concat3(".old-", app, "");
	trash = concat3(".remove-", app, TRASH_SUFFIX);
	if (is_rt) {
		if (runtime_dependents(&d, app, &deps, &dep_count))
			goto out;
		if (dep_count > 0) {
			struct sbuf sb = { NULL, 0, 0 };

			for (i = 0; i < dep_count; i++) {
				if (i > 0)
					sbuf_add(&sb, ", ", 2);
				sbuf_add(&sb, deps[i], strlen(deps[i]));
			}
			gc_fail("invalid", "%s is required by %s", app, sb.s);
			sbuf_free(&sb);
			goto out;
		}
	}
	if (store_state(&d, &st))
		goto out;
	/* The rename to .remove-<id>-gizlet-card is one block write. */
	if (room_beside(target_dir, backup ? old_name : app, &room))
		goto out;
	if (backup)
		room += dirblk_need(idlen + 5) - dirblk_need(idlen);
	if (room < grow(idlen, strlen(trash))) {
		gc_fail("unsupported", "the directory block that holds %s is too full to remove it safely",
			app);
		goto out;
	}
	if (!is_rt && check_atomic_room(d.store, "origins.json", 0))
		goto out;
	if (st.rt_commit && st.rt_has_origin && d.runtimes && strcmp(st.rt_id->str, app)) {
		ext2_ino_t rdir;
		int lr = look(d.runtimes, st.rt_id->str, &rdir, NULL);

		if (lr < 0 || (!lr && check_atomic_room(rdir, "origin.json", 0)))
			goto out;
	}
	if (card_begin_write())
		goto out;
	/*
	 * Library::remove's rename, then the origin goes, then the folder:
	 * the handheld deletes the folder before it rewrites origins.json, so
	 * an uninstall cut short there leaves the origin of an app that is
	 * gone (which nothing reads); this way only a cut during the rewrite
	 * does. Recovery deletes .remove-* either way.
	 */
	if (recover(&d, &st))
		goto fail;
	if (!is_rt && !d.store && fsx_mkdir(d.device, "store", 0700, 0, &d.store))
		goto fail;
	if (fsx_rename(target_dir, app, trash))
		goto fail;
	if (!is_rt) {
		origins_remove(&st.origins, app);
		if (write_origins(&d, &st.origins))
			goto fail;
	}
	if (fsx_remove(target_dir, trash))
		goto fail;
	if (!is_rt && gc_runtimes(&d, &gc_list, &gc_count))
		goto fail;
	if (card_flush())
		goto out;
	*result = cJSON_CreateObject();
	cJSON_AddBoolToObject(*result, "removed", 1);
	if (gc_count > 0) {
		cJSON *arr = cJSON_AddArrayToObject(*result, "gc_runtimes");

		for (i = 0; i < gc_count; i++)
			cJSON_AddItemToArray(arr, cJSON_CreateString(gc_list[i]));
	}
	rc = 0;
	goto out;
fail:
	{
		struct gc_error saved = gc_err;

		gc_clear_error();
		card_flush();
		gc_err = saved;
	}
out:
	for (i = 0; i < dep_count; i++)
		free(deps[i]);
	free(deps);
	for (i = 0; i < gc_count; i++)
		free(gc_list[i]);
	free(gc_list);
	store_state_free(&st);
	free(old_name);
	free(trash);
	return rc;
}

/* ---- Schema 5 single-asset operations: asset_add and asset_remove ---- */

static int app_or_id_arg(const cJSON *args, const char **app)
{
	const cJSON *v = cJSON_GetObjectItemCaseSensitive(args, "app");

	if (!v)
		v = cJSON_GetObjectItemCaseSensitive(args, "id");
	*app = cJSON_GetStringValue(v);
	if (!*app)
		return gc_fail("invalid", "app must name the app's ID");
	if (!app_id_ok(*app, strlen(*app)))
		return gc_fail("invalid", "%s is not an app ID", *app);
	return 0;
}

/* Locates an installed app or service folder by ID (accounting for app recovery).
 * Sets *pkg_ino, *is_service, *backup; returns 0 on success or -1 with gc_err. */
static int find_installed_pkg(const struct dirs *d, const char *app,
			      ext2_ino_t *pkg_ino, int *is_service, int *backup)
{
	struct ext2_inode_large inode;
	ext2_ino_t ino;
	int rc;

	*pkg_ino = 0;
	*is_service = 0;
	*backup = 0;
	rc = pkg_entry(d->apps, app, &ino, &inode, backup);
	if (rc < 0)
		return -1;
	if (!rc) {
		if (!LINUX_S_ISDIR(inode.i_mode))
			return gc_fail("invalid", "device/packages/apps/%s is not a folder", app);
		*pkg_ino = ino;
		return 0;
	}
	rc = look(d->services, app, &ino, &inode);
	if (rc < 0)
		return -1;
	if (!rc) {
		if (!LINUX_S_ISDIR(inode.i_mode))
			return gc_fail("invalid", "device/packages/services/%s is not a folder", app);
		*pkg_ino = ino;
		*is_service = 1;
		return 0;
	}
	{
		char *old = concat3(".old-", app, "");
		int orc = look(d->services, old, &ino, NULL);

		free(old);
		if (orc < 0)
			return -1;
		if (!orc)
			return gc_fail("unsupported",
				       "%s is a service with an incomplete update; start the handheld once",
				       app);
	}
	rc = pkg_entry(d->runtimes, app, &ino, &inode, backup);
	if (rc < 0)
		return -1;
	if (!rc)
		return gc_fail("invalid", "%s is a runtime; runtimes cannot have assets", app);
	return gc_fail("not_found", "%s is not installed", app);
}

struct cs_entry {
	char *rel;
	char *mounted;
	unsigned char sha[32];
};

static void free_cs_entries(struct cs_entry *entries, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++) {
		free(entries[i].rel);
		free(entries[i].mounted);
	}
	free(entries);
}

/* Parses a CHECKSUMS file (either an asset's .CHECKSUMS when is_asset != 0, or a
 * code package's root CHECKSUMS when is_asset == 0). Appends unique entries into
 * *out / *count / *cap, deduplicating via `seen` (rust_lowercase of mounted path). */
static int parse_checksums_entries(const char *data, size_t len, const char *mount,
				   int is_asset, struct cs_entry **out, size_t *count,
				   size_t *cap, struct pathset *seen,
				   char *why, size_t whylen)
{
	size_t pos = 0, n, i;
	const char *line;
	struct pathset local_seen = { NULL, 0, 0 };
	int saw_asset_json = 0;

	if (!rust_utf8_ok(data, len)) {
		snprintf(why, whylen, "CHECKSUMS is not valid UTF-8");
		return -1;
	}
	while (next_line(data, len, &pos, &line, &n)) {
		const char *sep = NULL, *rel_p;
		size_t tl, sl, rl;
		char hexbuf[65], *rel, *mounted;
		unsigned char digest[32];

		rust_trim(line, n, &tl);
		if (!tl)
			continue;
		for (i = 0; i + 1 < n; i++)
			if (line[i] == ' ' && line[i + 1] == ' ') {
				sep = line + i;
				break;
			}
		if (!sep) {
			snprintf(why, whylen, "malformed CHECKSUMS line");
			goto bad;
		}
		sl = (size_t) (sep - line);
		if (sl != 64) {
			snprintf(why, whylen, "bad sha256 length in CHECKSUMS");
			goto bad;
		}
		memcpy(hexbuf, line, 64);
		hexbuf[64] = 0;
		if (parse_hex64(hexbuf, hexbuf, digest)) {
			snprintf(why, whylen, "invalid hex digest in CHECKSUMS");
			goto bad;
		}
		rel_p = sep + 2;
		rl = n - sl - 2;
		if (!rl || memchr(rel_p, 0, rl)) {
			snprintf(why, whylen, "invalid path in CHECKSUMS");
			goto bad;
		}
		rel = gc_xmalloc(rl + 1);
		memcpy(rel, rel_p, rl);
		rel[rl] = 0;
		if (zip_name_problem(rel) != NULL || is_gizlet_path(rel) || !strcmp(rel, CHECKSUMS) ||
		    (is_asset && has_manifest_basename(rel))) {
			free(rel);
			snprintf(why, whylen, "forbidden path in CHECKSUMS");
			goto bad;
		}
		if (!pathset_insert(&local_seen, rust_lowercase(rel))) {
			free(rel);
			snprintf(why, whylen, "duplicate entry in CHECKSUMS");
			goto bad;
		}
		if (is_asset && !strcmp(rel, ASSET_META)) {
			saw_asset_json = 1;
			free(rel);
			continue;
		}
		mounted = is_asset ? mount_join(mount, rel) : gc_strdup(rel);
		if (is_asset && (is_gizlet_path(mounted) || has_manifest_basename(mounted) ||
				 !strcmp(mounted, CHECKSUMS))) {
			free(rel);
			free(mounted);
			snprintf(why, whylen, "forbidden mounted path in CHECKSUMS");
			goto bad;
		}
		if (seen && !pathset_insert(seen, rust_lowercase(mounted))) {
			free(rel);
			free(mounted);
			continue;
		}
		if (*count == *cap) {
			*cap = *cap ? *cap * 2 : 32;
			*out = realloc(*out, *cap * sizeof(**out));
			if (!*out) {
				fputs("gizlet-card: out of memory\n", stderr);
				exit(1);
			}
		}
		(*out)[*count].rel = rel;
		(*out)[*count].mounted = mounted;
		memcpy((*out)[*count].sha, digest, 32);
		(*count)++;
	}
	if (is_asset && !saw_asset_json) {
		snprintf(why, whylen, "CHECKSUMS does not list asset.json");
		goto bad;
	}
	pathset_free(&local_seen);
	return 0;
bad:
	pathset_free(&local_seen);
	return -1;
}

static const char *manifest_asset_mount(const struct manifest *m, const char *name)
{
	size_t i;

	for (i = 0; i < m->nassets; i++)
		if (jv_eq(m->assets[i].name, name))
			return m->assets[i].mount ? m->assets[i].mount->str : "";
	return "";
}

/* Collects every path owned by the code package (manifest.json, CHECKSUMS, and all
 * files in root CHECKSUMS) plus every other installed asset's .CHECKSUMS entries. */
static int collect_protected_paths(ext2_ino_t pkg_ino, const struct manifest *m,
				   const char *skip_asset, struct pathset *prot_r,
				   struct pathset *prot_a, unsigned long long *other_meta_entries,
				   unsigned long long *other_meta_bytes)
{
	char *data = NULL, why[256];
	size_t len = 0, i, j;
	ext2_ino_t giz_dir = 0, assets_dir = 0;
	int rc;

	pathset_insert(prot_r, rust_lowercase(MANIFEST));
	pathset_insert(prot_a, ascii_lower_str(MANIFEST));
	pathset_insert(prot_r, rust_lowercase(CHECKSUMS));
	pathset_insert(prot_a, ascii_lower_str(CHECKSUMS));

	rc = read_text(pkg_ino, CHECKSUMS, MAX_CHECKSUMS_BYTES, 1, &data, &len);
	if (rc < 0)
		return -1;
	if (!rc) {
		struct cs_entry *ce = NULL;
		size_t nce = 0, cap = 0;

		if (!parse_checksums_entries(data, len, "", 0, &ce, &nce, &cap, NULL, why, sizeof(why))) {
			for (i = 0; i < nce; i++) {
				pathset_insert(prot_r, rust_lowercase(ce[i].mounted));
				pathset_insert(prot_a, ascii_lower_str(ce[i].mounted));
			}
		}
		free_cs_entries(ce, nce);
		free(data);
		data = NULL;
	}

	if (subdir(pkg_ino, ".gizlet", &giz_dir))
		return -1;
	if (!giz_dir)
		return 0;
	if (subdir(giz_dir, "assets", &assets_dir))
		return -1;
	if (!assets_dir)
		return 0;
	{
		struct fsx_entry *e;
		size_t n;

		if (fsx_list(assets_dir, &e, &n))
			return -1;
		for (i = 0; i < n; i++) {
			const char *ename = e[i].name;
			const char *stem = ename;
			size_t elen = strlen(ename), slen;
			struct ext2_inode_large inode;
			char aname[64];

			if (fsx_read_inode(e[i].ino, &inode)) {
				fsx_free_list(e, n);
				return -1;
			}
			if (!LINUX_S_ISREG(inode.i_mode))
				continue;
			if (!strncmp(ename, ".adding-", 8)) {
				stem = ename + 8;
				elen -= 8;
			}
			if (elen <= 10 || strcmp(stem + elen - 10, ".CHECKSUMS"))
				continue;
			slen = elen - 10;
			if (slen >= sizeof(aname) || !gc_asset_name_ok(stem, slen))
				continue;
			memcpy(aname, stem, slen);
			aname[slen] = 0;
			if (!strcmp(aname, skip_asset))
				continue;
			if (other_meta_entries)
				(*other_meta_entries)++;
			if (other_meta_bytes)
				(*other_meta_bytes) += EXT2_I_SIZE(&inode);
			if (EXT2_I_SIZE(&inode) > MAX_CHECKSUMS_BYTES)
				continue;
			rc = read_text(assets_dir, ename, MAX_CHECKSUMS_BYTES, 1, &data, &len);
			if (rc < 0) {
				fsx_free_list(e, n);
				return -1;
			}
			if (!rc) {
				const char *mt = manifest_asset_mount(m, aname);
				struct cs_entry *ce = NULL;
				size_t nce = 0, cap = 0;

				if (!parse_checksums_entries(data, len, mt, 1, &ce, &nce, &cap,
							     NULL, why, sizeof(why))) {
					for (j = 0; j < nce; j++) {
						pathset_insert(prot_r, rust_lowercase(ce[j].mounted));
						pathset_insert(prot_a, ascii_lower_str(ce[j].mounted));
					}
				}
				free_cs_entries(ce, nce);
				free(data);
				data = NULL;
			}
		}
		fsx_free_list(e, n);
	}
	return 0;
}

static int any_prefix_in_pathset(const struct pathset *s, const char *path,
				 int include_self, int use_rust)
{
	const char *p;

	for (p = path; ; p++) {
		if (*p == '/' || (!*p && include_self)) {
			size_t len = (size_t) (p - path);

			if (len > 0) {
				char *sub = gc_xmalloc(len + 1), *low;
				int hit;

				memcpy(sub, path, len);
				sub[len] = 0;
				low = use_rust ? rust_lowercase(sub) : ascii_lower_str(sub);
				free(sub);
				hit = pathset_has(s, low);
				free(low);
				if (hit)
					return 1;
			}
		}
		if (!*p)
			break;
	}
	return 0;
}

struct pkg_walk {
	const struct pathset *old_owned_r;
	struct pathset exist_files_r, exist_files_a;
	struct pathset exist_dirs_r, exist_dirs_a;
	unsigned long long entries;
	unsigned long long bytes;
};

static int walk_pkg_tree(ext2_ino_t dir, const char *prefix, int depth,
			 struct pkg_walk *w, int *has_non_owned)
{
	struct fsx_entry *e;
	size_t n, i;
	int rc = 0;

	*has_non_owned = 0;
	if (depth > 128)
		return gc_fail("invalid", "installed package directory nested too deeply");
	if (fsx_list(dir, &e, &n))
		return -1;
	for (i = 0; i < n && !rc; i++) {
		struct ext2_inode_large inode;
		char *rel;

		if (!prefix[0] && is_gizlet_path(e[i].name))
			continue;
		rel = prefix[0] ? concat3(prefix, "/", e[i].name) : gc_strdup(e[i].name);
		if (fsx_read_inode(e[i].ino, &inode)) {
			free(rel);
			rc = -1;
			break;
		}
		if (LINUX_S_ISDIR(inode.i_mode)) {
			int sub_non_owned = 0;
			struct fsx_entry *se = NULL;
			size_t sn = 0;

			rc = walk_pkg_tree(e[i].ino, rel, depth + 1, w, &sub_non_owned);
			if (!rc && !sub_non_owned) {
				if (fsx_list(e[i].ino, &se, &sn))
					rc = -1;
				else
					fsx_free_list(se, sn);
			}
			if (!rc && (sub_non_owned || sn == 0)) {
				pathset_insert(&w->exist_dirs_r, rust_lowercase(rel));
				pathset_insert(&w->exist_dirs_a, ascii_lower_str(rel));
				w->entries++;
				*has_non_owned = 1;
			}
		} else {
			char *lr = rust_lowercase(rel);

			if (pathset_has(w->old_owned_r, lr)) {
				free(lr);
			} else {
				pathset_insert(&w->exist_files_r, lr);
				pathset_insert(&w->exist_files_a, ascii_lower_str(rel));
				w->entries++;
				if (LINUX_S_ISREG(inode.i_mode))
					w->bytes += EXT2_I_SIZE(&inode);
				*has_non_owned = 1;
			}
		}
		free(rel);
	}
	fsx_free_list(e, n);
	return rc;
}

static int remove_rel_file(ext2_ino_t root, const char *rel, int *removed,
			   unsigned long long *bytes)
{
	const char *slash = strrchr(rel, '/'), *base;
	ext2_ino_t parent = root, fino;
	struct ext2_inode_large inode;
	int rc;

	*removed = 0;
	if (bytes)
		*bytes = 0;
	if (slash) {
		char *pdir = gc_xmalloc((size_t) (slash - rel) + 1);

		memcpy(pdir, rel, (size_t) (slash - rel));
		pdir[slash - rel] = 0;
		rc = fsx_walk_from(root, pdir, &parent);
		free(pdir);
		if (rc) {
			if (gc_err.code && !strcmp(gc_err.code, "not_found")) {
				gc_clear_error();
				return 0;
			}
			return -1;
		}
		base = slash + 1;
	} else {
		base = rel;
	}
	rc = look(parent, base, &fino, &inode);
	if (rc < 0)
		return -1;
	if (rc > 0)
		return 0;
	if (!LINUX_S_ISREG(inode.i_mode))
		return gc_fail("invalid", "%s is not a regular file", rel);
	if (bytes)
		*bytes = EXT2_I_SIZE(&inode);
	if (fsx_remove(parent, base))
		return -1;
	*removed = 1;
	return 0;
}

static size_t count_slashes(const char *s)
{
	size_t n = 0;

	while (*s)
		if (*s++ == '/')
			n++;
	return n;
}

static int cmp_dir_deepest(const void *a, const void *b)
{
	const char *sa = *(const char *const *) a;
	const char *sb = *(const char *const *) b;
	size_t da = count_slashes(sa), db = count_slashes(sb);

	if (da != db)
		return db > da ? 1 : -1;
	return strcmp(sa, sb);
}

static void add_dir_ancestors(struct pathset *set, char ***list, size_t *n, size_t *cap,
			      const char *path, int include_self)
{
	const char *p;

	if (!path || !*path)
		return;
	for (p = path; ; p++) {
		if (*p == '/' || (!*p && include_self)) {
			size_t len = (size_t) (p - path);

			if (len > 0) {
				char *sub = gc_xmalloc(len + 1);

				memcpy(sub, path, len);
				sub[len] = 0;
				if (!is_gizlet_path(sub) && pathset_insert(set, gc_strdup(sub))) {
					if (*n == *cap) {
						*cap = *cap ? *cap * 2 : 16;
						*list = realloc(*list, *cap * sizeof(**list));
						if (!*list) {
							fputs("gizlet-card: out of memory\n", stderr);
							exit(1);
						}
					}
					(*list)[(*n)++] = sub;
				} else {
					free(sub);
				}
			}
		}
		if (!*p)
			break;
	}
}

/* Removes now-empty directories strictly inside pkg_ino (never pkg_ino itself and
 * never .gizlet). Checks deepest paths first. */
static int prune_empty_parents(ext2_ino_t pkg_ino, char *const *file_paths, size_t nfiles,
			       const char *extra_dir)
{
	struct pathset seen = { NULL, 0, 0 };
	char **dirs = NULL;
	size_t ndirs = 0, cap = 0, i;
	int rc = 0;

	for (i = 0; i < nfiles; i++)
		add_dir_ancestors(&seen, &dirs, &ndirs, &cap, file_paths[i], 0);
	if (extra_dir && extra_dir[0])
		add_dir_ancestors(&seen, &dirs, &ndirs, &cap, extra_dir, 1);
	if (ndirs > 1)
		qsort(dirs, ndirs, sizeof(*dirs), cmp_dir_deepest);
	for (i = 0; i < ndirs && !rc; i++) {
		const char *slash = strrchr(dirs[i], '/'), *base;
		ext2_ino_t parent = pkg_ino, dino;
		struct ext2_inode_large inode;
		struct fsx_entry *e;
		size_t en;
		int lrc;

		if (slash) {
			char *pdir = gc_xmalloc((size_t) (slash - dirs[i]) + 1);

			memcpy(pdir, dirs[i], (size_t) (slash - dirs[i]));
			pdir[slash - dirs[i]] = 0;
			lrc = fsx_walk_from(pkg_ino, pdir, &parent);
			free(pdir);
			if (lrc) {
				if (gc_err.code && !strcmp(gc_err.code, "not_found")) {
					gc_clear_error();
					continue;
				}
				rc = -1;
				break;
			}
			base = slash + 1;
		} else {
			base = dirs[i];
		}
		lrc = look(parent, base, &dino, &inode);
		if (lrc < 0) {
			rc = -1;
			break;
		}
		if (lrc > 0 || !LINUX_S_ISDIR(inode.i_mode))
			continue;
		if (fsx_list(dino, &e, &en)) {
			rc = -1;
			break;
		}
		fsx_free_list(e, en);
		if (en == 0 && fsx_remove(parent, base))
			rc = -1;
	}
	for (i = 0; i < ndirs; i++)
		free(dirs[i]);
	free(dirs);
	pathset_free(&seen);
	return rc;
}

static void origin_set_asset(struct origin *o, const struct manifest *m,
			     const struct req_asset *ra)
{
	struct origin_asset *arr;
	size_t cap = o->nassets + 1, k = 0, i, j;
	unsigned char *used;

	arr = calloc(cap, sizeof(*arr));
	used = calloc(o->nassets ? o->nassets : 1, 1);
	if (!arr || !used) {
		fputs("gizlet-card: out of memory\n", stderr);
		exit(1);
	}
	/* Emit assets in manifest.json declaration order. */
	for (j = 0; j < m->nassets; j++) {
		if (jv_eq(m->assets[j].name, ra->name)) {
			arr[k].name = json_new_string(ra->name);
			arr[k].mount = json_new_string(ra->mount);
			arr[k].size = ra->size;
			arr[k].sha256 = json_new_string(ra->sha);
			k++;
			for (i = 0; i < o->nassets; i++)
				if (jv_eq(o->assets[i].name, ra->name))
					used[i] = 1;
			continue;
		}
		for (i = 0; i < o->nassets; i++) {
			if (!used[i] && jv_eq(o->assets[i].name, m->assets[j].name->str)) {
				arr[k].name = json_copy(o->assets[i].name);
				arr[k].mount = json_copy(o->assets[i].mount);
				arr[k].size = o->assets[i].size;
				arr[k].sha256 = json_copy(o->assets[i].sha256);
				used[i] = 1;
				k++;
				break;
			}
		}
	}
	for (i = 0; i < o->nassets; i++) {
		if (!used[i]) {
			arr[k].name = json_copy(o->assets[i].name);
			arr[k].mount = json_copy(o->assets[i].mount);
			arr[k].size = o->assets[i].size;
			arr[k].sha256 = json_copy(o->assets[i].sha256);
			k++;
		}
	}
	for (i = 0; i < o->nassets; i++) {
		json_free(o->assets[i].name);
		json_free(o->assets[i].mount);
		json_free(o->assets[i].sha256);
	}
	free(o->assets);
	free(used);
	o->assets = arr;
	o->nassets = k;
}

static int origin_remove_asset(struct origin *o, const char *name)
{
	size_t i;
	int removed = 0;

	for (i = 0; i < o->nassets; ) {
		if (jv_eq(o->assets[i].name, name)) {
			json_free(o->assets[i].name);
			json_free(o->assets[i].mount);
			json_free(o->assets[i].sha256);
			memmove(&o->assets[i], &o->assets[i + 1],
				(o->nassets - i - 1) * sizeof(*o->assets));
			o->nassets--;
			removed = 1;
		} else {
			i++;
		}
	}
	return removed;
}

struct bufsrc {
	const char *data;
	size_t len, pos;
};

static long long bufsrc_read(void *priv, void *buf, size_t len)
{
	struct bufsrc *s = priv;
	size_t n = s->len - s->pos < len ? s->len - s->pos : len;

	memcpy(buf, s->data + s->pos, n);
	s->pos += n;
	return (long long) n;
}

static int parse_asset_add(const cJSON *args, const char **app, struct req_asset *ra)
{
	const cJSON *ao, *v_mount, *v_src, *v_path, *v_inbox;
	const char *aname, *asha;
	int nsrc = 0;

	memset(ra, 0, sizeof(*ra));
	if (app_or_id_arg(args, app))
		return -1;
	ao = cJSON_GetObjectItemCaseSensitive(args, "asset");
	if (!cJSON_IsObject(ao))
		return gc_fail("invalid", "asset_add requires an asset object");
	aname = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(ao, "name"));
	if (!aname || !gc_asset_name_ok(aname, strlen(aname)))
		return gc_fail("invalid", "invalid asset name %s", aname ? aname : "(none)");
	ra->name = aname;
	v_mount = cJSON_GetObjectItemCaseSensitive(ao, "mount");
	if (!v_mount || cJSON_IsNull(v_mount)) {
		ra->mount = "";
	} else if (!cJSON_IsString(v_mount) ||
		   !gc_asset_mount_ok(v_mount->valuestring, strlen(v_mount->valuestring))) {
		return gc_fail("invalid", "asset %s has an invalid mount path", aname);
	} else {
		ra->mount = v_mount->valuestring;
	}
	if (whole_number(cJSON_GetObjectItemCaseSensitive(ao, "size"), &ra->size))
		return gc_fail("invalid", "asset %s: size must be a whole number", aname);
	asha = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(ao, "sha256"));
	if (parse_hex64(asha, ra->sha, ra->digest))
		return gc_fail("invalid", "asset %s: sha256 must be 64 hex digits", aname);
	v_src = cJSON_GetObjectItemCaseSensitive(ao, "src");
	if (v_src && !cJSON_IsNull(v_src)) {
		if (!cJSON_IsString(v_src) || !v_src->valuestring[0])
			return gc_fail("invalid", "asset %s: bad src", aname);
		ra->src = v_src->valuestring;
		nsrc++;
	}
	v_path = cJSON_GetObjectItemCaseSensitive(ao, "path");
	if (v_path && !cJSON_IsNull(v_path)) {
		if (!cJSON_IsString(v_path) || !v_path->valuestring[0])
			return gc_fail("invalid", "asset %s: bad path", aname);
		ra->src = v_path->valuestring;
		nsrc++;
	}
	v_inbox = cJSON_GetObjectItemCaseSensitive(ao, "inbox");
	if (v_inbox && !cJSON_IsNull(v_inbox)) {
		if (!cJSON_IsString(v_inbox) || !inbox_asset_name_ok(v_inbox->valuestring))
			return gc_fail("invalid", "asset %s: bad inbox filename", aname);
		ra->inbox = v_inbox->valuestring;
		nsrc++;
	}
	if (nsrc != 1)
		return gc_fail("invalid", "asset %s must specify exactly one of src, path, or inbox",
			       aname);
	return 0;
}

int op_asset_add(const cJSON *args, cJSON **result)
{
	const char *app;
	struct req_asset ra;
	struct dirs d;
	struct store_state st;
	struct manifest m;
	struct asset_pkg ap;
	struct pathset prot_r = { NULL, 0, 0 }, prot_a = { NULL, 0, 0 };
	struct pathset old_owned_r = { NULL, 0, 0 };
	struct pkg_walk walk;
	struct cs_entry *old_entries = NULL;
	size_t n_old = 0, cap_old = 0, i, slot_idx = (size_t) -1;
	unsigned char *reuse_inplace = NULL, *old_keep = NULL;
	char **prune_paths = NULL;
	size_t n_prune = 0;
	char stamp[48], why[256], *cname = NULL, *adding = NULL;
	ext2_ino_t pkg_ino = 0, giz_dir = 0, assets_dir = 0, meta_dir = 0, tmp_ino = 0;
	int is_service = 0, backup = 0, replaced = 0, have_adding = 0, have_cname = 0;
	int has_non_owned = 0, rc = -1;
	unsigned long long other_meta_entries = 0, other_meta_bytes = 0;
	unsigned long long new_unpacked = 0, write_bytes = 0, result_files = 0, result_bytes = 0;
	unsigned long long needed_blocks = 0;
	uint64_t prog_done = 0, prog_total = 0;
	long long free_bytes;
	long oidx;
	blk64_t prefer_blk = 0;

	memset(&st, 0, sizeof(st));
	memset(&m, 0, sizeof(m));
	memset(&ap, 0, sizeof(ap));
	memset(&walk, 0, sizeof(walk));
	if (parse_asset_add(args, &app, &ra))
		return -1;
	if (card_open() || card_can_write() || open_dirs(&d))
		return -1;
	if (find_installed_pkg(&d, app, &pkg_ino, &is_service, &backup))
		return -1;
	rc = load_app(pkg_ino, app, &m, stamp);
	if (rc < 0)
		goto out;
	if (rc) {
		rc = -1;
		gc_fail("invalid", "%s is installed, but its manifest does not load", app);
		goto out;
	}
	rc = -1;
	if (m.runtime || m.service != is_service) {
		gc_fail("invalid", "%s manifest kind mismatch", app);
		goto out;
	}
	if (m.schema < 4) {
		gc_fail("not_found", "%s does not declare any assets", app);
		goto out;
	}
	for (i = 0; i < m.nassets; i++) {
		if (jv_eq(m.assets[i].name, ra.name)) {
			slot_idx = i;
			break;
		}
	}
	if (slot_idx == (size_t) -1) {
		gc_fail("not_found", "asset %s is not declared in %s's manifest", ra.name, app);
		goto out;
	}
	if (!m.assets[slot_idx].download) {
		gc_fail("invalid", "asset %s has download=false and cannot be added from a .gzla",
			ra.name);
		goto out;
	}
	{
		const char *mm = m.assets[slot_idx].mount ? m.assets[slot_idx].mount->str : "";

		if (strcmp(mm, ra.mount)) {
			gc_fail("invalid", "asset %s mount `%s` does not match manifest `%s`",
				ra.name, ra.mount, mm);
			goto out;
		}
	}
	if (m.assets[slot_idx].size != ra.size || !jv_eq(m.assets[slot_idx].sha256, ra.sha)) {
		gc_fail("checksum", "asset %s size or sha256 does not match manifest.json", ra.name);
		goto out;
	}
	if (store_state(&d, &st))
		goto out;

	/* Open and verify the .gzla archive before touching the card. */
	ap.req = &ra;
	prog_total = ra.size * 3;
	if (open_archive(&d, ra.src, ra.inbox, ra.size, ra.digest, &ap.pk, &prog_done, &prog_total))
		goto out;
	if (zip_entries(&ap.pk.src, &ap.pk.e, &ap.pk.n))
		goto out;
	if (scan_asset(&ap, app, &prog_done, &prog_total))
		goto out;

	/* Collect code-owned and other-asset-owned paths, plus any existing files of this slot. */
	if (collect_protected_paths(pkg_ino, &m, ra.name, &prot_r, &prot_a,
				    &other_meta_entries, &other_meta_bytes))
		goto out;

	cname = concat3(ra.name, ".", CHECKSUMS);
	adding = concat3(".adding-", cname, "");
	if (dir_or_missing(pkg_ino, ".gizlet", ".gizlet", &giz_dir))
		goto out;
	if (giz_dir && dir_or_missing(giz_dir, "assets", ".gizlet/assets", &assets_dir))
		goto out;
	if (assets_dir) {
		char *old_data = NULL;
		size_t old_len = 0;
		int lrc;

		lrc = look(assets_dir, cname, &tmp_ino, NULL);
		if (lrc < 0)
			goto out;
		if (!lrc) {
			replaced = 1;
			have_cname = 1;
			lrc = read_text(assets_dir, cname, MAX_CHECKSUMS_BYTES, 1, &old_data, &old_len);
			if (lrc < 0)
				goto out;
			if (lrc > 0 || parse_checksums_entries(old_data, old_len, ra.mount, 1,
							       &old_entries, &n_old, &cap_old,
							       &old_owned_r, why, sizeof(why))) {
				free(old_data);
				gc_fail("invalid", "corrupt existing .gizlet/assets/%s: %s",
					cname, lrc > 0 ? "unreadable" : why);
				goto out;
			}
			free(old_data);
			old_data = NULL;
		}
		lrc = look(assets_dir, adding, &tmp_ino, NULL);
		if (lrc < 0)
			goto out;
		if (!lrc) {
			have_adding = 1;
			lrc = read_text(assets_dir, adding, MAX_CHECKSUMS_BYTES, 1, &old_data, &old_len);
			if (lrc < 0)
				goto out;
			if (!lrc) {
				/* Best-effort merge of partial files from an interrupted asset_add. */
				parse_checksums_entries(old_data, old_len, ra.mount, 1,
							&old_entries, &n_old, &cap_old,
							&old_owned_r, why, sizeof(why));
				free(old_data);
				old_data = NULL;
			}
		}
		/* Never allow existing CHECKSUMS to claim a code or other-asset path. */
		for (i = 0; i < n_old; i++) {
			char *lr = rust_lowercase(old_entries[i].mounted);
			char *la = ascii_lower_str(old_entries[i].mounted);
			int bad = pathset_has(&prot_r, lr) || pathset_has(&prot_a, la);

			free(lr);
			free(la);
			if (bad) {
				gc_fail("invalid",
					"existing .gizlet/assets/%s references protected path %s",
					cname, old_entries[i].mounted);
				goto out;
			}
		}
	}

	/* Walk installed package tree to detect collisions and check combined limits. */
	walk.old_owned_r = &old_owned_r;
	if (walk_pkg_tree(pkg_ino, "", 0, &walk, &has_non_owned))
		goto out;
	if (walk.entries + other_meta_entries > MAX_COMBINED_ENTRIES ||
	    ap.pk.n > MAX_COMBINED_ENTRIES - (walk.entries + other_meta_entries)) {
		gc_fail("invalid", "combined package has more than %d entries", MAX_COMBINED_ENTRIES);
		goto out;
	}
	for (i = 0; i < ap.pk.n; i++) {
		if (!ap.pk.e[i].dir) {
			if (ap.pk.e[i].size > MAX_SPLIT_TOTAL_BYTES - new_unpacked) {
				gc_fail("invalid", "combined package is larger than 4 GiB unpacked");
				goto out;
			}
			new_unpacked += ap.pk.e[i].size;
		}
	}
	if (walk.bytes + other_meta_bytes > MAX_SPLIT_TOTAL_BYTES ||
	    new_unpacked > MAX_SPLIT_TOTAL_BYTES - (walk.bytes + other_meta_bytes)) {
		gc_fail("invalid", "combined package is larger than 4 GiB unpacked");
		goto out;
	}

	if (ra.mount[0]) {
		if (any_prefix_in_pathset(&walk.exist_files_r, ra.mount, 1, 1) ||
		    any_prefix_in_pathset(&walk.exist_files_a, ra.mount, 1, 0) ||
		    any_prefix_in_pathset(&prot_r, ra.mount, 1, 1) ||
		    any_prefix_in_pathset(&prot_a, ra.mount, 1, 0)) {
			gc_fail("invalid", "path collision on mount \"%s\"", ra.mount);
			goto out;
		}
	}

	reuse_inplace = calloc(ap.pk.n ? ap.pk.n : 1, 1);
	old_keep = calloc(n_old ? n_old : 1, 1);
	if (!reuse_inplace || !old_keep) {
		fputs("gizlet-card: out of memory\n", stderr);
		exit(1);
	}

	for (i = 0; i < ap.pk.n; i++) {
		const struct zentry *e = &ap.pk.e[i];
		char *mp, *lr, *la;
		size_t k;

		if (is_asset_meta_file(e))
			continue;
		mp = mount_join(ra.mount, e->name);
		lr = rust_lowercase(mp);
		la = ascii_lower_str(mp);

		if (any_prefix_in_pathset(&walk.exist_files_r, mp, 1, 1) ||
		    any_prefix_in_pathset(&walk.exist_files_a, mp, 1, 0) ||
		    any_prefix_in_pathset(&prot_r, mp, 1, 1) ||
		    any_prefix_in_pathset(&prot_a, mp, 1, 0)) {
			gc_fail("invalid", "path collision across packages: \"%s\"", mp);
			free(mp);
			free(lr);
			free(la);
			goto out;
		}
		if (!e->dir &&
		    (pathset_has(&walk.exist_dirs_r, lr) || pathset_has(&walk.exist_dirs_a, la))) {
			gc_fail("invalid", "path collision: \"%s\" is both a file and a folder", mp);
			free(mp);
			free(lr);
			free(la);
			goto out;
		}
		/* Check against Schema 5 download=false slots with non-empty mount. */
		if (m.schema == 5) {
			for (k = 0; k < m.nassets; k++) {
				const char *sm;

				if (m.assets[k].download)
					continue;
				sm = m.assets[k].mount ? m.assets[k].mount->str : "";
				if (!sm[0])
					continue;
				if ((!e->dir && paths_overlap_ci(mp, sm)) ||
				    (e->dir && m.assets[k].is_file && path_eq_or_under_ci(mp, sm))) {
					gc_fail("invalid",
						"path collision between \"%s\" and local asset mount \"%s\"",
						mp, sm);
					free(mp);
					free(lr);
					free(la);
					goto out;
				}
			}
		}

		if (!e->dir) {
			int want_mode = e->executable || (m.entry && jv_eq(m.entry, mp)) ?
					GC_PACKAGE_EXEC_MODE : GC_PACKAGE_FILE_MODE;

			result_files++;
			result_bytes += e->size;
			/* If replacing/resuming and exact path already exists with matching mode,
			 * size, and SHA-256, reuse it in place without rewriting blocks. */
			if (pathset_has(&old_owned_r, lr)) {
				long match_old = -1;

				for (k = 0; k < n_old; k++)
					if (!strcmp(old_entries[k].mounted, mp)) {
						match_old = (long) k;
						break;
					}
				if (match_old >= 0) {
					ext2_ino_t fino;
					struct ext2_inode_large finode;

					if (!fsx_walk_from(pkg_ino, mp, &fino) &&
					    !fsx_read_inode(fino, &finode) &&
					    LINUX_S_ISREG(finode.i_mode) &&
					    (finode.i_mode & 07777) == (unsigned) want_mode &&
					    EXT2_I_SIZE(&finode) == e->size) {
						unsigned char actual[32];
						unsigned long long asz;

						if (prog_done + e->size > prog_total)
							prog_total = prog_done + e->size;
						if (!fsx_hash(fino, actual, &asz, &prog_done,
							      prog_total, mp) &&
						    asz == e->size &&
						    !memcmp(actual, ap.pk.sha[i], 32)) {
							reuse_inplace[i] = 1;
							old_keep[match_old] = 1;
						} else if (gc_err.code &&
							   !strcmp(gc_err.code, "interrupted")) {
							free(mp);
							free(lr);
							free(la);
							goto out;
						}
					}
					gc_clear_error();
				}
			}
			if (!reuse_inplace[i]) {
				needed_blocks += fsx_blocks_for(e->size);
				write_bytes += e->size;
			}
		}
		free(mp);
		free(lr);
		free(la);
	}
	result_files++;
	result_bytes += ap.sums_len;
	needed_blocks += fsx_blocks_for(ap.sums_len) + count_dirs(&ap.pk) + 4 + 16;

	free_bytes = card_free_bytes();
	if ((long long) (needed_blocks * FS->blocksize) > free_bytes) {
		gc_fail_space((long long) (needed_blocks * FS->blocksize), free_bytes);
		goto out;
	}

	/* Check atomic directory block room before starting writes. */
	if (assets_dir && have_cname) {
		unsigned room = 0, need = dirblk_need(strlen(adding));

		if (room_beside(assets_dir, cname, &room))
			goto out;
		if (have_adding) {
			blk64_t b1 = 0, b2 = 0;

			if (!dirblk_find(assets_dir, cname, &b1, NULL) &&
			    !dirblk_find(assets_dir, adding, &b2, NULL) && b1 == b2)
				room += need;
			gc_clear_error();
		}
		if (room < need) {
			gc_fail("unsupported",
				"the directory block holding .gizlet/assets/%s is too full to replace it safely",
				cname);
			goto out;
		}
	}
	oidx = origins_find(&st.origins, app);
	if (oidx >= 0 || st.commit) {
		if (check_atomic_room(d.store, "origins.json", 0))
			goto out;
	}
	if (st.rt_commit && st.rt_has_origin && d.runtimes) {
		ext2_ino_t rdir;
		int lr = look(d.runtimes, st.rt_id->str, &rdir, NULL);

		if (lr < 0 || (!lr && check_atomic_room(rdir, "origin.json", 0)))
			goto out;
	}

	/* Writes */
	if (card_begin_write())
		goto out;
	if (recover(&d, &st))
		goto fail;
	/* Re-lookup origins index after recovery. */
	oidx = origins_find(&st.origins, app);

	/* 1. Prepare .gizlet/assets/ and write .adding-<name>.CHECKSUMS first so any
	 *    interrupted attempt is recorded and cleanly resumed/removed on retry. */
	if (make_dirs(pkg_ino, ".gizlet/assets", 0, &meta_dir, NULL) || dirblk_unindex(meta_dir))
		goto fail;
	if (have_adding && fsx_remove(meta_dir, adding))
		goto fail;
	if (have_cname) {
		unsigned room = 0;

		if (dirblk_find(meta_dir, cname, &prefer_blk, &room))
			goto fail;
		if (room < dirblk_need(strlen(adding))) {
			gc_fail("unsupported",
				"no room beside .gizlet/assets/%s in its directory block", cname);
			goto fail;
		}
	} else {
		if (dirblk_pick(meta_dir, dirblk_need(strlen(adding)), &prefer_blk))
			goto fail;
	}
	{
		struct bufsrc bs = { ap.sums_data, ap.sums_len, 0 };

		if (fsx_create(meta_dir, adding, GC_PACKAGE_FILE_MODE, ap.sums_len,
			       bufsrc_read, &bs, NULL, NULL, 0, adding, prefer_blk, &tmp_ino))
			goto fail;
	}

	/* 2. Remove stale files from an older copy or interrupted add, then prune empty dirs. */
	if (n_old > 0) {
		prune_paths = gc_xmalloc(n_old * sizeof(*prune_paths));
		for (i = 0; i < n_old; i++) {
			int did_rm = 0;

			if (old_keep[i])
				continue;
			if (remove_rel_file(pkg_ino, old_entries[i].mounted, &did_rm, NULL))
				goto fail;
			prune_paths[n_prune++] = old_entries[i].mounted;
		}
		if (n_prune > 0 && prune_empty_parents(pkg_ino, prune_paths, n_prune, NULL))
			goto fail;
	}

	/* 3. Unpack all new/changed entries from the .gzla archive. */
	prog_total = prog_done + write_bytes;
	if (ra.mount[0]) {
		ext2_ino_t mdir;

		if (make_dirs(pkg_ino, ra.mount, 0, &mdir, NULL))
			goto fail;
	}
	for (i = 0; i < ap.pk.n; i++) {
		const struct zentry *e = &ap.pk.e[i];
		unsigned char sha[32];
		const char *base;
		struct zsrc s;
		ext2_ino_t parent, ino;
		char *mp;
		int mode, wrc;

		if (is_asset_meta_file(e))
			continue;
		if (!e->dir && reuse_inplace[i])
			continue;
		mp = mount_join(ra.mount, e->name);
		if (e->dir) {
			wrc = make_dirs(pkg_ino, mp, 0, &parent, NULL);
			free(mp);
			if (wrc)
				goto fail;
			continue;
		}
		if (make_dirs(pkg_ino, mp, 1, &parent, &base)) {
			free(mp);
			goto fail;
		}
		mode = e->executable || (m.entry && jv_eq(m.entry, mp)) ?
		       GC_PACKAGE_EXEC_MODE : GC_PACKAGE_FILE_MODE;
		s.z = zip_stream(&ap.pk.src, e, 1);
		if (!s.z) {
			free(mp);
			goto fail;
		}
		wrc = fsx_create(parent, base, mode, e->size, zsrc_read, &s, sha,
				 &prog_done, prog_total, mp, 0, &ino);
		zip_close(s.z);
		if (wrc) {
			free(mp);
			goto fail;
		}
		if (memcmp(sha, ap.pk.sha[i], 32)) {
			gc_fail("checksum", "%s: %s changed while it was copied",
				ap.pk.label, e->name);
			free(mp);
			goto fail;
		}
		free(mp);
	}

	/* 4. Atomically publish .gizlet/assets/<name>.CHECKSUMS in one block write. */
	if (have_cname) {
		int sw = dirblk_swap(meta_dir, adding, cname);

		if (sw) {
			if (sw == 1)
				gc_fail("unsupported",
					"no room beside .gizlet/assets/%s in its directory block",
					cname);
			goto fail;
		}
		if (fsx_remove(meta_dir, adding) || fsx_touch(meta_dir))
			goto fail;
	} else {
		if (dirblk_rename(meta_dir, adding, cname) || fsx_touch(meta_dir))
			goto fail;
	}

	/* 5. Sync device/store/origins.json if this app has a Store origin. */
	if (oidx >= 0) {
		if (!d.store && fsx_mkdir(d.device, "store", 0700, 0, &d.store))
			goto fail;
		origin_set_asset(&st.origins.o[oidx], &m, &ra);
		if (write_origins(&d, &st.origins))
			goto fail;
	}
	if (card_flush())
		goto out;

	*result = cJSON_CreateObject();
	cJSON_AddStringToObject(*result, "id", app);
	cJSON_AddStringToObject(*result, "name", ra.name);
	cJSON_AddStringToObject(*result, "mount", ra.mount);
	cJSON_AddItemToObject(*result, "files", gc_num((long long) result_files));
	cJSON_AddItemToObject(*result, "bytes", gc_num((long long) result_bytes));
	cJSON_AddBoolToObject(*result, "replaced", replaced);
	rc = 0;
	goto out;

fail:
	{
		struct gc_error saved = gc_err;

		gc_clear_error();
		card_flush();
		gc_err = saved;
	}
out:
	free(prune_paths);
	free(reuse_inplace);
	free(old_keep);
	free(cname);
	free(adding);
	free_cs_entries(old_entries, n_old);
	pathset_free(&prot_r);
	pathset_free(&prot_a);
	pathset_free(&old_owned_r);
	pathset_free(&walk.exist_files_r);
	pathset_free(&walk.exist_files_a);
	pathset_free(&walk.exist_dirs_r);
	pathset_free(&walk.exist_dirs_a);
	asset_pkg_close(&ap);
	manifest_free(&m);
	store_state_free(&st);
	return rc;
}

int op_asset_remove(const cJSON *args, cJSON **result)
{
	const char *app, *aname, *slot_mount;
	struct dirs d;
	struct store_state st;
	struct manifest m;
	struct pathset prot_r = { NULL, 0, 0 }, prot_a = { NULL, 0, 0 };
	struct pathset seen_r = { NULL, 0, 0 };
	struct cs_entry *entries = NULL;
	size_t n_entries = 0, cap_entries = 0, i, slot_idx = (size_t) -1;
	char **prune_paths = NULL;
	char stamp[48], why[256], *cname = NULL, *adding = NULL;
	ext2_ino_t pkg_ino = 0, giz_dir = 0, assets_dir = 0, tmp_ino = 0;
	struct ext2_inode_large inode;
	int is_service = 0, backup = 0, have_cname = 0, have_adding = 0, origin_has = 0, rc = -1;
	unsigned long long removed_files = 0, removed_bytes = 0;
	unsigned long long cname_bytes = 0, adding_bytes = 0;
	long oidx;

	memset(&st, 0, sizeof(st));
	memset(&m, 0, sizeof(m));
	if (app_or_id_arg(args, &app))
		return -1;
	aname = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(args, "name"));
	if (!aname || !gc_asset_name_ok(aname, strlen(aname)))
		return gc_fail("invalid", "invalid asset name %s", aname ? aname : "(none)");
	if (card_open() || card_can_write() || open_dirs(&d))
		return -1;
	if (find_installed_pkg(&d, app, &pkg_ino, &is_service, &backup))
		return -1;
	rc = load_app(pkg_ino, app, &m, stamp);
	if (rc < 0)
		goto out;
	if (rc) {
		rc = -1;
		gc_fail("invalid", "%s is installed, but its manifest does not load", app);
		goto out;
	}
	rc = -1;
	if (m.runtime || m.service != is_service) {
		gc_fail("invalid", "%s manifest kind mismatch", app);
		goto out;
	}
	if (m.schema < 4) {
		gc_fail("not_found", "%s does not declare any assets", app);
		goto out;
	}
	for (i = 0; i < m.nassets; i++) {
		if (jv_eq(m.assets[i].name, aname)) {
			slot_idx = i;
			break;
		}
	}
	if (slot_idx == (size_t) -1) {
		gc_fail("not_found", "asset %s is not declared in %s's manifest", aname, app);
		goto out;
	}
	if (m.assets[slot_idx].required) {
		gc_fail("asset_required", "asset %s is required by %s and cannot be removed",
			aname, app);
		goto out;
	}
	if (!m.assets[slot_idx].download) {
		gc_fail("invalid", "asset %s is not a downloadable hosted asset", aname);
		goto out;
	}
	slot_mount = m.assets[slot_idx].mount ? m.assets[slot_idx].mount->str : "";
	if (store_state(&d, &st))
		goto out;

	oidx = origins_find(&st.origins, app);
	if (oidx >= 0) {
		for (i = 0; i < st.origins.o[oidx].nassets; i++)
			if (jv_eq(st.origins.o[oidx].assets[i].name, aname)) {
				origin_has = 1;
				break;
			}
	}

	cname = concat3(aname, ".", CHECKSUMS);
	adding = concat3(".adding-", cname, "");
	if (dir_or_missing(pkg_ino, ".gizlet", ".gizlet", &giz_dir))
		goto out;
	if (giz_dir && dir_or_missing(giz_dir, "assets", ".gizlet/assets", &assets_dir))
		goto out;
	if (assets_dir) {
		int lrc = look(assets_dir, cname, &tmp_ino, &inode);

		if (lrc < 0)
			goto out;
		if (!lrc) {
			if (!LINUX_S_ISREG(inode.i_mode)) {
				gc_fail("invalid", ".gizlet/assets/%s is not a regular file", cname);
				goto out;
			}
			have_cname = 1;
			cname_bytes = EXT2_I_SIZE(&inode);
		}
		lrc = look(assets_dir, adding, &tmp_ino, &inode);
		if (lrc < 0)
			goto out;
		if (!lrc) {
			if (!LINUX_S_ISREG(inode.i_mode)) {
				gc_fail("invalid", ".gizlet/assets/%s is not a regular file", adding);
				goto out;
			}
			have_adding = 1;
			adding_bytes = EXT2_I_SIZE(&inode);
		}
	}

	if (!have_cname && !have_adding) {
		/* Not installed on disk. Clean up any stale origin entry if present. */
		if (origin_has) {
			if (check_atomic_room(d.store, "origins.json", 0))
				goto out;
			if (st.rt_commit && st.rt_has_origin && d.runtimes) {
				ext2_ino_t rdir;
				int lr = look(d.runtimes, st.rt_id->str, &rdir, NULL);

				if (lr < 0 || (!lr && check_atomic_room(rdir, "origin.json", 0)))
					goto out;
			}
			if (card_begin_write())
				goto out;
			if (recover(&d, &st))
				goto fail;
			oidx = origins_find(&st.origins, app);
			if (oidx >= 0 && origin_remove_asset(&st.origins.o[oidx], aname)) {
				if (write_origins(&d, &st.origins))
					goto fail;
			}
			if (card_flush())
				goto out;
		}
		*result = cJSON_CreateObject();
		cJSON_AddStringToObject(*result, "id", app);
		cJSON_AddStringToObject(*result, "name", aname);
		cJSON_AddBoolToObject(*result, "removed", 0);
		cJSON_AddItemToObject(*result, "files", gc_num(0));
		cJSON_AddItemToObject(*result, "bytes", gc_num(0));
		rc = 0;
		goto out;
	}

	/* Parse and strictly validate every path in .CHECKSUMS before writing anything. */
	if (collect_protected_paths(pkg_ino, &m, aname, &prot_r, &prot_a, NULL, NULL))
		goto out;
	if (have_cname) {
		char *data = NULL;
		size_t len = 0;
		int lrc = read_text(assets_dir, cname, MAX_CHECKSUMS_BYTES, 1, &data, &len);

		if (lrc < 0)
			goto out;
		if (lrc > 0 || parse_checksums_entries(data, len, slot_mount, 1,
						       &entries, &n_entries, &cap_entries,
						       &seen_r, why, sizeof(why))) {
			free(data);
			gc_fail("invalid", "corrupt .gizlet/assets/%s: %s",
				cname, lrc > 0 ? "unreadable" : why);
			goto out;
		}
		free(data);
	}
	if (have_adding) {
		char *data = NULL;
		size_t len = 0;
		int lrc = read_text(assets_dir, adding, MAX_CHECKSUMS_BYTES, 1, &data, &len);

		if (lrc < 0)
			goto out;
		if (!lrc) {
			/* Best-effort parse: a crash mid-write of .adding- may leave zeros
			 * with no asset files written yet; we still remove .adding- cleanly. */
			parse_checksums_entries(data, len, slot_mount, 1,
						&entries, &n_entries, &cap_entries,
						&seen_r, why, sizeof(why));
			free(data);
		}
	}
	for (i = 0; i < n_entries; i++) {
		char *lr = rust_lowercase(entries[i].mounted);
		char *la = ascii_lower_str(entries[i].mounted);
		int bad = pathset_has(&prot_r, lr) || pathset_has(&prot_a, la);
		ext2_ino_t fino;

		free(lr);
		free(la);
		if (bad) {
			gc_fail("invalid", "asset %s CHECKSUMS references protected path %s",
				aname, entries[i].mounted);
			goto out;
		}
		/* Pre-verify every existing target is a regular file (no symlinks/dirs). */
		if (fsx_walk_from(pkg_ino, entries[i].mounted, &fino)) {
			if (gc_err.code && !strcmp(gc_err.code, "not_found")) {
				gc_clear_error();
				continue;
			}
			goto out;
		}
		if (fsx_read_inode(fino, &inode))
			goto out;
		if (!LINUX_S_ISREG(inode.i_mode)) {
			gc_fail("invalid", "%s is not a regular file", entries[i].mounted);
			goto out;
		}
	}
	if (origin_has || st.commit) {
		if (check_atomic_room(d.store, "origins.json", 0))
			goto out;
	}
	if (st.rt_commit && st.rt_has_origin && d.runtimes) {
		ext2_ino_t rdir;
		int lr = look(d.runtimes, st.rt_id->str, &rdir, NULL);

		if (lr < 0 || (!lr && check_atomic_room(rdir, "origin.json", 0)))
			goto out;
	}

	/* Writes */
	if (card_begin_write())
		goto out;
	if (recover(&d, &st))
		goto fail;
	/* 1. Drop asset from origins.json first so a cut removal can never be reused. */
	oidx = origins_find(&st.origins, app);
	if (oidx >= 0 && origin_remove_asset(&st.origins.o[oidx], aname)) {
		if (write_origins(&d, &st.origins))
			goto fail;
	}
	/* 2. Remove every regular file listed in CHECKSUMS (inode released before unlink). */
	if (n_entries > 0)
		prune_paths = gc_xmalloc(n_entries * sizeof(*prune_paths));
	for (i = 0; i < n_entries; i++) {
		int did_rm = 0;
		unsigned long long fbytes = 0;

		if (remove_rel_file(pkg_ino, entries[i].mounted, &did_rm, &fbytes))
			goto fail;
		if (did_rm) {
			removed_files++;
			removed_bytes += fbytes;
		}
		prune_paths[i] = entries[i].mounted;
	}
	/* 3. Prune now-empty parent directories strictly inside <pkg_dir> (never <pkg_dir>
	 *    or .gizlet). */
	if (prune_empty_parents(pkg_ino, prune_paths, n_entries, slot_mount))
		goto fail;
	/* 4. Remove .gizlet/assets/<name>.CHECKSUMS (and any .adding-<name>.CHECKSUMS). */
	if (have_adding) {
		if (fsx_remove(assets_dir, adding))
			goto fail;
		removed_files++;
		removed_bytes += adding_bytes;
	}
	if (have_cname) {
		if (fsx_remove(assets_dir, cname))
			goto fail;
		removed_files++;
		removed_bytes += cname_bytes;
	}
	if (card_flush())
		goto out;

	*result = cJSON_CreateObject();
	cJSON_AddStringToObject(*result, "id", app);
	cJSON_AddStringToObject(*result, "name", aname);
	cJSON_AddBoolToObject(*result, "removed", 1);
	cJSON_AddItemToObject(*result, "files", gc_num((long long) removed_files));
	cJSON_AddItemToObject(*result, "bytes", gc_num((long long) removed_bytes));
	rc = 0;
	goto out;

fail:
	{
		struct gc_error saved = gc_err;

		gc_clear_error();
		card_flush();
		gc_err = saved;
	}
out:
	free(prune_paths);
	free(cname);
	free(adding);
	free_cs_entries(entries, n_entries);
	pathset_free(&prot_r);
	pathset_free(&prot_a);
	pathset_free(&seen_r);
	manifest_free(&m);
	store_state_free(&st);
	return rc;
}
