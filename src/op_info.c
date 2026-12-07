/*
 * gizlet-card: the info operation. Everything the desktop shows about a
 * card, read straight from the data filesystem.
 *
 * Copyright (C) 2026 Gizlet contributors. GPL-2.0; see LICENSE.
 */
#include "gc.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

/* The directory at path, or 0 when it is missing or not a directory. */
static ext2_ino_t find_dir(const char *path)
{
	struct ext2_inode_large inode;
	ext2_ino_t ino;

	if (fsx_walk(path, &ino) || fsx_read_inode(ino, &inode) ||
	    !LINUX_S_ISDIR(inode.i_mode)) {
		gc_clear_error();
		return 0;
	}
	return ino;
}

static cJSON *read_json_at(const char *dir, const char *name)
{
	ext2_ino_t d = find_dir(dir);
	int present;

	if (!d)
		return NULL;
	return fsx_read_json(d, name, &present);
}

static unsigned long long tree_bytes(ext2_ino_t dir, int depth);

static void add_packages(cJSON *list, const char *kind, const char *path)
{
	ext2_ino_t dir = find_dir(path);
	struct fsx_entry *e;
	size_t n, i;

	if (!dir || fsx_list(dir, &e, &n)) {
		gc_clear_error();
		return;
	}
	for (i = 0; i < n; i++) {
		struct ext2_inode_large inode;
		cJSON *manifest, *p;
		int present;

		if (e[i].name[0] == '.' || !gc_utf8_valid(e[i].name, strlen(e[i].name)))
			continue;
		if (fsx_read_inode(e[i].ino, &inode) || !LINUX_S_ISDIR(inode.i_mode)) {
			gc_clear_error();
			continue;
		}
		manifest = fsx_read_json(e[i].ino, "manifest.json", &present);
		if (!cJSON_IsObject(manifest)) {
			cJSON_Delete(manifest);
			continue;
		}
		p = cJSON_CreateObject();
		cJSON_AddStringToObject(p, "kind", kind);
		cJSON_AddStringToObject(p, "id", e[i].name);
		cJSON_AddItemToObject(p, "manifest", manifest);
		/* What an uninstall frees: apps.rs disk_size, every file's bytes. */
		cJSON_AddItemToObject(p, "bytes", gc_num((long long) tree_bytes(e[i].ino, 0)));
		cJSON_AddItemToArray(list, p);
	}
	fsx_free_list(e, n);
}

static unsigned long long tree_bytes(ext2_ino_t dir, int depth)
{
	struct fsx_entry *e;
	size_t n, i;
	unsigned long long total = 0;

	if (depth > 1024 || fsx_list(dir, &e, &n)) {
		gc_clear_error();
		return 0;
	}
	for (i = 0; i < n; i++) {
		struct ext2_inode_large inode;

		if (fsx_read_inode(e[i].ino, &inode)) {
			gc_clear_error();
			continue;
		}
		if (LINUX_S_ISREG(inode.i_mode))
			total += EXT2_I_SIZE(&inode);
		else if (LINUX_S_ISDIR(inode.i_mode))
			total += tree_bytes(e[i].ino, depth + 1);
	}
	fsx_free_list(e, n);
	return total;
}

/* ---- a package's unpacked size, from its zip central directory ---- */

#define ZIP_EOCD_LEN 22
#define ZIP_TAIL_MAX (ZIP_EOCD_LEN + 65535)
#define ZIP_CD_MAX (64u << 20)

static unsigned le16(const unsigned char *p)
{
	return p[0] | (unsigned) p[1] << 8;
}

static unsigned long le32(const unsigned char *p)
{
	return le16(p) | (unsigned long) le16(p + 2) << 16;
}

static unsigned long long le64(const unsigned char *p)
{
	return le32(p) | (unsigned long long) le32(p + 4) << 32;
}

static int file_pread(ext2_file_t f, unsigned long long pos, void *buf,
		      unsigned len)
{
	unsigned got;

	if (ext2fs_file_llseek(f, pos, EXT2_SEEK_SET, NULL))
		return -1;
	while (len) {
		if (ext2fs_file_read(f, buf, len, &got) || !got)
			return -1;
		buf = (char *) buf + got;
		len -= got;
	}
	return 0;
}

/*
 * The sum of the uncompressed sizes of a zip's entries and their number,
 * read from its central directory (zip64 included). -1 when the file is not
 * a single-disk zip whose end record closes the file.
 */
static int zip_unpacked(ext2_ino_t ino, unsigned long long size,
			unsigned long long *bytes, unsigned long long *entries)
{
	ext2_file_t f;
	unsigned char *tail = NULL, *cd = NULL, z64[56];
	unsigned long long tail_start, eocd, cd_off, cd_size, count, k, p, sum = 0;
	unsigned tail_len;
	long i;
	int rc = -1;

	if (size < ZIP_EOCD_LEN || ext2fs_file_open(card.fs, ino, 0, &f))
		return -1;
	tail_len = size < ZIP_TAIL_MAX ? (unsigned) size : ZIP_TAIL_MAX;
	tail_start = size - tail_len;
	tail = gc_xmalloc(tail_len);
	if (file_pread(f, tail_start, tail, tail_len))
		goto out;
	/* The end record, its comment reaching the end of the file. */
	for (i = (long) tail_len - ZIP_EOCD_LEN; i >= 0; i--)
		if (le32(tail + i) == 0x06054b50 &&
		    i + ZIP_EOCD_LEN + le16(tail + i + 20) == tail_len)
			break;
	if (i < 0 || le16(tail + i + 4) || le16(tail + i + 6))
		goto out;
	eocd = tail_start + i;
	count = le16(tail + i + 10);
	cd_size = le32(tail + i + 12);
	cd_off = le32(tail + i + 16);
	/* A zip64 end record, named by the locator just before. */
	if (eocd >= 20 && i >= 20 && le32(tail + i - 20) == 0x07064b50) {
		unsigned long long at = le64(tail + i - 12);

		if (le32(tail + i - 16) || le32(tail + i - 4) > 1 ||
		    at + sizeof(z64) > eocd - 20 ||
		    file_pread(f, at, z64, sizeof(z64)) ||
		    le32(z64) != 0x06064b50 || le32(z64 + 16) || le32(z64 + 20))
			goto out;
		count = le64(z64 + 32);
		cd_size = le64(z64 + 40);
		cd_off = le64(z64 + 48);
		eocd = at;
	}
	/* Every entry takes at least 46 bytes of the central directory. */
	if (cd_off > eocd || cd_size > eocd - cd_off || cd_size > ZIP_CD_MAX ||
	    count > cd_size / 46)
		goto out;
	cd = gc_xmalloc(cd_size ? (size_t) cd_size : 1);
	if (cd_size && file_pread(f, cd_off, cd, (unsigned) cd_size))
		goto out;
	for (k = 0, p = 0; k < count; k++) {
		const unsigned char *e = cd + p, *x;
		unsigned long long unpacked;
		unsigned nlen, xlen, clen, xl;

		if (cd_size - p < 46 || le32(e) != 0x02014b50)
			goto out;
		nlen = le16(e + 28);
		xlen = le16(e + 30);
		clen = le16(e + 32);
		if (cd_size - p - 46 < (unsigned long long) nlen + xlen + clen)
			goto out;
		unpacked = le32(e + 24);
		if (unpacked == 0xffffffffUL) {
			/* Zip64 extra field: the uncompressed size comes first. */
			for (x = e + 46 + nlen, xl = xlen; xl >= 4; ) {
				unsigned id = le16(x), len = le16(x + 2);

				if (len > xl - 4)
					break;
				if (id == 1 && len >= 8) {
					unpacked = le64(x + 4);
					break;
				}
				x += 4 + len;
				xl -= 4 + len;
			}
			if (unpacked == 0xffffffffUL)
				goto out;
		}
		if (unpacked > ~0ULL - sum)
			goto out;
		sum += unpacked;
		p += 46 + (unsigned long long) nlen + xlen + clen;
	}
	*bytes = sum;
	*entries = count;
	rc = 0;
out:
	free(cd);
	free(tail);
	ext2fs_file_close(f);
	return rc;
}

static int is_package_name(const char *name)
{
	size_t n = strlen(name);

	return n > 4 && !strcmp(name + n - 4, ".gzl");
}

static cJSON *inbox_list(void)
{
	cJSON *list = cJSON_CreateArray();
	ext2_ino_t dir = find_dir("device/inbox");
	struct fsx_entry *e;
	size_t n, i;

	if (!dir || fsx_list(dir, &e, &n)) {
		gc_clear_error();
		return list;
	}
	for (i = 0; i < n; i++) {
		struct ext2_inode_large inode;
		unsigned long long bytes = 0;
		cJSON *item;

		if (!gc_utf8_valid(e[i].name, strlen(e[i].name)))
			continue;
		if (fsx_read_inode(e[i].ino, &inode)) {
			gc_clear_error();
			continue;
		}
		if (LINUX_S_ISREG(inode.i_mode))
			bytes = EXT2_I_SIZE(&inode);
		else if (LINUX_S_ISDIR(inode.i_mode))
			bytes = tree_bytes(e[i].ino, 0);
		item = cJSON_CreateObject();
		cJSON_AddStringToObject(item, "name", e[i].name);
		cJSON_AddItemToObject(item, "bytes", gc_num((long long) bytes));
		if (LINUX_S_ISREG(inode.i_mode) && is_package_name(e[i].name)) {
			unsigned long long unpacked, entries;

			if (!zip_unpacked(e[i].ino, bytes, &unpacked, &entries) &&
			    unpacked <= (unsigned long long) LLONG_MAX) {
				cJSON_AddItemToObject(item, "unpacked_bytes",
						      gc_num((long long) unpacked));
				cJSON_AddItemToObject(item, "unpacked_entries",
						      gc_num((long long) entries));
			}
		}
		cJSON_AddItemToArray(list, item);
	}
	fsx_free_list(e, n);
	return list;
}

/* The value of `name = ...` in profile.ini, "" without one. */
static char *profile_name(ext2_ino_t dir)
{
	ext2_ino_t ino;
	char *data, *line, *next, *result = NULL;
	size_t len;

	if (fsx_lookup(dir, "profile.ini", &ino) ||
	    fsx_read_small(ino, 1u << 20, &data, &len)) {
		gc_clear_error();
		return gc_strdup("");
	}
	for (line = data; line && *line && !result; line = next) {
		char *eq, *k, *kend, *v, *vend;

		next = strchr(line, '\n');
		if (next)
			*next++ = 0;
		eq = strchr(line, '=');
		if (!eq)
			continue;
		k = line;
		while (*k == ' ' || *k == '\t')
			k++;
		kend = eq;
		while (kend > k && (kend[-1] == ' ' || kend[-1] == '\t'))
			kend--;
		if (kend - k != 4 || strncmp(k, "name", 4))
			continue;
		v = eq + 1;
		while (*v == ' ' || *v == '\t')
			v++;
		vend = v + strlen(v);
		while (vend > v && (vend[-1] == ' ' || vend[-1] == '\t' || vend[-1] == '\r'))
			vend--;
		*vend = 0;
		result = gc_strdup(gc_utf8_valid(v, strlen(v)) ? v : "");
	}
	free(data);
	return result ? result : gc_strdup("");
}

static cJSON *profiles_list(void)
{
	cJSON *list = cJSON_CreateArray();
	ext2_ino_t dir = find_dir("profiles");
	struct fsx_entry *e;
	size_t n, i;

	if (!dir || fsx_list(dir, &e, &n)) {
		gc_clear_error();
		return list;
	}
	for (i = 0; i < n; i++) {
		struct ext2_inode_large inode;
		ext2_ino_t ini;
		cJSON *item;
		char *name;

		if (e[i].name[0] == '.' || !gc_utf8_valid(e[i].name, strlen(e[i].name)))
			continue;
		if (fsx_read_inode(e[i].ino, &inode) || !LINUX_S_ISDIR(inode.i_mode) ||
		    fsx_lookup(e[i].ino, "profile.ini", &ini)) {
			gc_clear_error();
			continue;
		}
		name = profile_name(e[i].ino);
		item = cJSON_CreateObject();
		cJSON_AddStringToObject(item, "id", e[i].name);
		cJSON_AddStringToObject(item, "name", name);
		cJSON_AddItemToArray(list, item);
		free(name);
	}
	fsx_free_list(e, n);
	return list;
}

static cJSON *or_null(cJSON *v)
{
	return v ? v : cJSON_CreateNull();
}

int op_info(const cJSON *args, cJSON **result)
{
	cJSON *r, *packages, *origins;

	(void) args;
	if (card_open())
		return -1;
	r = cJSON_CreateObject();
	cJSON_AddItemToObject(r, "free_bytes", gc_num(card_free_bytes()));
	packages = cJSON_AddArrayToObject(r, "packages");
	add_packages(packages, "app", "device/packages/apps");
	add_packages(packages, "service", "device/packages/services");
	origins = read_json_at("device/store", "origins.json");
	if (!cJSON_IsObject(origins)) {
		cJSON_Delete(origins);
		origins = cJSON_CreateObject();
	}
	cJSON_AddItemToObject(r, "origins", origins);
	cJSON_AddItemToObject(r, "info", or_null(read_json_at("device", "info.json")));
	cJSON_AddItemToObject(r, "plan", or_null(read_json_at("device/inbox", "plan.json")));
	cJSON_AddItemToObject(r, "results", or_null(read_json_at("device/inbox", "results.json")));
	cJSON_AddItemToObject(r, "inbox", inbox_list());
	cJSON_AddItemToObject(r, "profiles", profiles_list());
	{
		char *boot = install_boot_profile();

		cJSON_AddItemToObject(r, "boot_profile",
				      boot ? cJSON_CreateString(boot) : cJSON_CreateNull());
		free(boot);
	}
	*result = r;
	return 0;
}
