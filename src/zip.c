/*
 * gizlet-card: a .gzl package's zip, read as the handheld's launcher reads
 * it: gizlet/os v0.5.1 launcher/src/apps.rs, `entries`, `package_manifest`
 * and `unpack`. Every rule below is theirs, in their order; where Rust
 * behaviour matters (to_lowercase, from_utf8_lossy, flate2's end of
 * stream) it is reproduced.
 *
 * Copyright (C) 2026 Gizlet contributors. GPL-2.0; see LICENSE.
 */
#include "gc.h"

#include <stdlib.h>
#include <string.h>

/* Only miniz's tinfl is built (the MINIZ_NO_* defines are in the Makefile). */
#include "miniz.h"

#define MAX_ENTRIES 20000
#define MAX_DIRECTORY_BYTES (16ULL << 20)

static unsigned u16_at(const unsigned char *b, size_t o)
{
	return b[o] | (unsigned) b[o + 1] << 8;
}

static unsigned long u32_at(const unsigned char *b, size_t o)
{
	return u16_at(b, o) | (unsigned long) u16_at(b, o + 2) << 16;
}

static int read_at(struct src *s, unsigned long long off, void *buf, size_t len)
{
	size_t got;

	if (off > s->size || s->pread(s->priv, off, buf, len, &got))
		return -1;
	return got == len ? 0 : -1;
}

static int bad(const char *what)
{
	return gc_fail("invalid", "is not a valid package: %s", what);
}

/* apps.rs name_problem */
static const char *name_problem(const char *name)
{
	const char *p, *part;

	if (!*name)
		return "is empty";
	if (name[0] == '/' || strchr(name, '\\') || strchr(name, ':'))
		return "is not a relative path";
	for (part = name;; part = p + 1) {
		size_t n;

		p = strchr(part, '/');
		n = p ? (size_t) (p - part) : strlen(part);
		if (n == 0 || (n == 1 && part[0] == '.') ||
		    (n == 2 && part[0] == '.' && part[1] == '.'))
			return "has an empty, . or .. part";
		if (!p)
			break;
	}
	return NULL;
}

const char *zip_name_problem(const char *name)
{
	return name_problem(name);
}

static int is_ascii(const unsigned char *s, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++)
		if (s[i] >= 0x80)
			return 0;
	return 1;
}

/* Rust's str::from_utf8: gc_utf8_valid, where NUL is a character too. */
static int utf8_ok(const unsigned char *s, size_t n)
{
	size_t i = 0;

	while (i < n) {
		size_t len;

		if (s[i] < 0x80) {
			i++;
			continue;
		}
		len = s[i] < 0xE0 ? 2 : s[i] < 0xF0 ? 3 : 4;
		if (i + len > n || !gc_utf8_valid((const char *) s + i, len))
			return 0;
		i += len;
	}
	return 1;
}

void zip_free_entries(struct zentry *e, size_t count)
{
	size_t i;

	for (i = 0; i < count; i++)
		free(e[i].name);
	free(e);
}

/* A set of strings, for the duplicate check. */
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

/* Adds k (owned); 0 if it was there. */
static int strset_insert(struct strset *s, char *k)
{
	size_t i;

	if ((s->n + 1) * 2 > s->cap) {
		struct strset b = { NULL, s->cap ? s->cap * 2 : 64, 0 };

		b.slot = calloc(b.cap, sizeof(char *));
		if (!b.slot) {
			fputs("gizlet-card: out of memory\n", stderr);
			exit(1);
		}
		for (i = 0; i < s->cap; i++)
			if (s->slot[i])
				strset_insert(&b, s->slot[i]);
		free(s->slot);
		*s = b;
	}
	for (i = hash_str(k) % s->cap; s->slot[i]; i = (i + 1) % s->cap)
		if (!strcmp(s->slot[i], k)) {
			free(k);
			return 0;
		}
	s->slot[i] = k;
	s->n++;
	return 1;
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

static char *ascii_lower(const char *s)
{
	char *out = gc_strdup(s), *p;

	for (p = out; *p; p++)
		if (*p >= 'A' && *p <= 'Z')
			*p += 32;
	return out;
}

static void strset_free(struct strset *s)
{
	size_t i;

	for (i = 0; i < s->cap; i++)
		free(s->slot[i]);
	free(s->slot);
}

/* apps.rs entries: the central directory, checked entry by entry. */
int zip_entries(struct src *s, struct zentry **out, size_t *count)
{
	unsigned long long len = s->size, tail_len, cd_size, cd_offset;
	unsigned char *tail = NULL, *cd = NULL;
	const unsigned char *e;
	struct zentry *list = NULL;
	struct strset seen = { NULL, 0, 0 };
	unsigned disk, cd_disk, count_here, n;
	size_t p = 0, k, i;
	long eocd;
	int rc = -1;

	*count = 0;
	tail_len = len < 22 + 0xffff ? len : 22 + 0xffff;
	tail = gc_xmalloc(tail_len ? (size_t) tail_len : 1);
	if (read_at(s, len - tail_len, tail, (size_t) tail_len)) {
		gc_fail("io", "cannot read the package");
		goto out;
	}
	for (eocd = (long) tail_len - 22; eocd >= 0; eocd--)
		if (u32_at(tail, eocd) == 0x06054b50)
			break;
	if (tail_len < 22 || eocd < 0) {
		bad("no zip directory");
		goto out;
	}
	e = tail + eocd;
	disk = u16_at(e, 4);
	cd_disk = u16_at(e, 6);
	count_here = u16_at(e, 8);
	n = u16_at(e, 10);
	cd_size = u32_at(e, 12);
	cd_offset = u32_at(e, 16);
	if (disk != 0 || cd_disk != 0 || count_here != n) {
		bad("split archives are not supported");
		goto out;
	}
	if (n == 0xffff || cd_size == 0xffffffffUL || cd_offset == 0xffffffffUL) {
		bad("ZIP64 is not supported");
		goto out;
	}
	if (n > MAX_ENTRIES) {
		bad("too many files");
		goto out;
	}
	if (cd_offset + cd_size > len) {
		bad("a damaged zip directory");
		goto out;
	}
	if (cd_size > MAX_DIRECTORY_BYTES) {
		bad("a zip directory larger than 16 MiB");
		goto out;
	}
	cd = gc_xmalloc(cd_size ? (size_t) cd_size : 1);
	if (read_at(s, cd_offset, cd, (size_t) cd_size)) {
		gc_fail("io", "cannot read the package");
		goto out;
	}
	list = calloc(n ? n : 1, sizeof(*list));
	if (!list) {
		fputs("gizlet-card: out of memory\n", stderr);
		exit(1);
	}
	for (k = 0; k < n; k++) {
		unsigned made_by, flags, method, name_len, extra_len, comment_len;
		unsigned long long compressed, size, local_offset;
		unsigned long external, mode, kind;
		const unsigned char *raw, *extra;
		size_t end, x;
		char *name;
		int dir;

		if (p + 46 > cd_size || u32_at(cd, p) != 0x02014b50) {
			bad("a damaged zip directory");
			goto out;
		}
		made_by = u16_at(cd, p + 4);
		flags = u16_at(cd, p + 8);
		method = u16_at(cd, p + 10);
		compressed = u32_at(cd, p + 20);
		size = u32_at(cd, p + 24);
		name_len = u16_at(cd, p + 28);
		extra_len = u16_at(cd, p + 30);
		comment_len = u16_at(cd, p + 32);
		external = u32_at(cd, p + 38);
		local_offset = u32_at(cd, p + 42);
		end = p + 46 + name_len + extra_len + comment_len;
		if (end > cd_size) {
			bad("a damaged zip directory");
			goto out;
		}
		raw = cd + p + 46;
		extra = raw + name_len;
		p = end;

		if (flags & 0x41) {
			bad("encrypted files");
			goto out;
		}
		if (compressed == 0xffffffffUL || size == 0xffffffffUL ||
		    local_offset == 0xffffffffUL) {
			bad("ZIP64 is not supported");
			goto out;
		}
		if (!(flags & 0x800) && !is_ascii(raw, name_len)) {
			bad("a file name that is neither ASCII nor UTF-8");
			goto out;
		}
		if (!utf8_ok(raw, name_len)) {
			bad("a file name that is not UTF-8");
			goto out;
		}
		for (x = 0; x + 4 <= extra_len; x += 4 + u16_at(extra, x + 2))
			if (u16_at(extra, x) == 0x7075) {
				bad("a renamed file (Unicode Path extra field)");
				goto out;
			}
		dir = name_len && raw[name_len - 1] == '/';
		name = gc_xmalloc(name_len + 1);
		memcpy(name, raw, name_len);
		name[name_len - (dir ? 1 : 0)] = 0;
		list[k].name = name;
		*count = k + 1;
		if (memchr(name, 0, name_len - (dir ? 1 : 0))) {
			/* A NUL inside the name: name_problem's '\0'. */
			gc_fail("invalid", "is not a valid package: a name is not a relative path");
			goto out;
		}
		{
			const char *problem = name_problem(name);

			if (problem) {
				gc_fail("invalid", "is not a valid package: \"%s\" %s", name, problem);
				goto out;
			}
		}
		mode = (made_by >> 8) == 3 ? external >> 16 : 0;
		kind = mode & 0170000;
		if (kind != 0 && kind != 0100000 && kind != 0040000) {
			gc_fail("invalid", "is not a valid package: \"%s\" is a link or a device", name);
			goto out;
		}
		if (mode & 06000) {
			gc_fail("invalid", "is not a valid package: \"%s\" is setuid or setgid", name);
			goto out;
		}
		if (!dir && method != 0 && method != 8) {
			gc_fail("invalid", "is not a valid package: \"%s\" uses compression method %u",
				name, method);
			goto out;
		}
		if (!strset_insert(&seen, rust_lowercase(name))) {
			gc_fail("invalid", "is not a valid package: \"%s\" appears twice", name);
			goto out;
		}
		list[k].method = method;
		list[k].compressed = compressed;
		list[k].size = size;
		list[k].local_offset = local_offset;
		list[k].dir = dir || kind == 0040000;
		list[k].executable = (mode & 0111) != 0;
	}
	/* A file may not also be a folder of another entry (eq_ignore_ascii_case
	 * on every parent; a set of the files' ASCII-lowered names finds them). */
	{
		struct strset files = { NULL, 0, 0 };

		for (i = 0; i < n; i++)
			if (!list[i].dir)
				strset_insert(&files, ascii_lower(list[i].name));
		for (k = 0; k < n; k++) {
			char *up = ascii_lower(list[k].name), *slash;
			int hit = 0;

			while (!hit && (slash = strrchr(up, '/'))) {
				*slash = 0;
				hit = strset_has(&files, up);
			}
			if (hit) {
				gc_fail("invalid", "is not a valid package: \"%s\" is both a file and a folder",
					up);
				free(up);
				strset_free(&files);
				goto out;
			}
			free(up);
		}
		strset_free(&files);
	}
	*out = list;
	*count = n;
	list = NULL;
	rc = 0;
out:
	if (list)
		zip_free_entries(list, *count);
	if (rc)
		*count = 0;
	strset_free(&seen);
	free(cd);
	free(tail);
	return rc;
}

/* ---- entry data ---- */

#define IN_SIZE (256u << 10)

struct zstream {
	struct src *src;
	unsigned long long pos, left;	/* compressed bytes still to read */
	unsigned method;
	int done, incomplete;
	tinfl_decompressor d;
	unsigned char *in;
	size_t in_have, in_off;
	unsigned char *dict;
	size_t dict_ofs, pend_off, pend_len;
};

/*
 * The local header at e's offset: its signature, and with check_name its
 * name (from_utf8_lossy, '/'s trimmed, must be e's). The data follows its
 * name and extra field, as both readers skip them.
 */
struct zstream *zip_stream(struct src *s, const struct zentry *e, int check_name)
{
	unsigned char local[30];
	unsigned long long data;
	struct zstream *z;
	size_t got;

	if (s->pread(s->priv, e->local_offset, local, 30, &got) || got != 30 ||
	    u32_at(local, 0) != 0x04034b50) {
		gc_fail("invalid", "the package has a damaged entry for %s", e->name);
		return NULL;
	}
	data = e->local_offset + 30;
	if (check_name) {
		size_t nlen = u16_at(local, 26), llen;
		unsigned char *name = gc_xmalloc(nlen + 1);
		char *lossy;

		if (s->pread(s->priv, data, name, nlen, &got) || got != nlen) {
			free(name);
			gc_fail("invalid", "the package has a damaged entry for %s", e->name);
			return NULL;
		}
		lossy = rust_lossy(name, nlen, &llen);
		free(name);
		while (llen && lossy[llen - 1] == '/')
			llen--;
		if (llen != strlen(e->name) || memcmp(lossy, e->name, llen)) {
			free(lossy);
			gc_fail("invalid", "the package names %s differently in its local header",
				e->name);
			return NULL;
		}
		free(lossy);
	}
	data += u16_at(local, 26) + u16_at(local, 28);
	z = calloc(1, sizeof(*z));
	if (!z) {
		fputs("gizlet-card: out of memory\n", stderr);
		exit(1);
	}
	z->src = s;
	z->pos = data;
	z->left = e->compressed;
	z->method = e->method;
	z->in = gc_xmalloc(IN_SIZE);
	if (z->method == 8) {
		z->dict = gc_xmalloc(TINFL_LZ_DICT_SIZE);
		tinfl_init(&z->d);
	}
	return z;
}

void zip_close(struct zstream *z)
{
	if (!z)
		return;
	free(z->in);
	free(z->dict);
	free(z);
}

/* Up to len compressed bytes into the input buffer; 0 at the end of the
 * entry's data or of the package. */
static int fill(struct zstream *z)
{
	size_t want, got;

	if (z->in_off < z->in_have || !z->left)
		return 0;
	want = z->left < IN_SIZE ? (size_t) z->left : IN_SIZE;
	if (z->pos >= z->src->size) {
		z->left = 0;
		z->in_have = z->in_off = 0;
		return 0;
	}
	if (z->src->pread(z->src->priv, z->pos, z->in, want, &got))
		return gc_fail("io", "cannot read the package");
	z->pos += got;
	z->left = got < want ? 0 : z->left - got;
	z->in_have = got;
	z->in_off = 0;
	return 0;
}

/*
 * The next bytes of the entry: 0 at its end. As flate2 1.1's
 * DeflateDecoder over the entry's compressed bytes: a corrupt stream is an
 * error at once; one whose data ends before its final block gives what it
 * holds, then an error when more is asked for.
 */
long long zip_read(struct zstream *z, void *buf, size_t len)
{
	unsigned char *out = buf;

	if (!len)
		return 0;
	if (z->method != 8) {
		if (fill(z))
			return -1;
		if (z->in_off == z->in_have)
			return 0;
		if (len > z->in_have - z->in_off)
			len = z->in_have - z->in_off;
		memcpy(out, z->in + z->in_off, len);
		z->in_off += len;
		return (long long) len;
	}
	while (!z->pend_len && !z->done) {
		size_t in_size, out_size = TINFL_LZ_DICT_SIZE - z->dict_ofs;
		tinfl_status st;

		if (z->incomplete)
			return gc_fail("invalid", "the package holds an incomplete deflate stream");
		if (fill(z))
			return -1;
		in_size = z->in_have - z->in_off;
		st = tinfl_decompress(&z->d, z->in + z->in_off, &in_size, z->dict,
				      z->dict + z->dict_ofs, &out_size,
				      z->left ? TINFL_FLAG_HAS_MORE_INPUT : 0);
		z->in_off += in_size;
		z->pend_off = z->dict_ofs;
		z->pend_len = out_size;
		z->dict_ofs = (z->dict_ofs + out_size) & (TINFL_LZ_DICT_SIZE - 1);
		if (st == TINFL_STATUS_DONE)
			z->done = 1;
		else if (st == TINFL_STATUS_FAILED_CANNOT_MAKE_PROGRESS)
			z->incomplete = 1;
		else if (st < 0)
			return gc_fail("invalid", "the package holds a corrupt deflate stream");
	}
	if (!z->pend_len)
		return 0;
	if (len > z->pend_len)
		len = z->pend_len;
	memcpy(out, z->dict + z->pend_off, len);
	z->pend_off += len;
	z->pend_len -= len;
	return (long long) len;
}
