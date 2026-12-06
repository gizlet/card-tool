/*
 * gizlet-card: the info operation. Everything the desktop shows about a
 * card, read straight from the data filesystem.
 *
 * Copyright (C) 2026 Gizlet contributors. GPL-2.0; see LICENSE.
 */
#include "gc.h"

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
		cJSON_AddItemToArray(list, p);
	}
	fsx_free_list(e, n);
}

static unsigned long long tree_bytes(ext2_ino_t dir, int depth)
{
	struct fsx_entry *e;
	size_t n, i;
	unsigned long long total = 0;

	if (depth > 32 || fsx_list(dir, &e, &n)) {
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
	*result = r;
	return 0;
}
