/*
 * gizlet-card: the grow operation. Extends MBR partition 3 to the end of
 * the card and grows the image's ext4 data filesystem to fill it offline.
 *
 * A port of gizlet/windows src/Gizlet.Core/Flash/Ext4Grow.cs and
 * CardLayout.GrowPartition (themselves ports of gizlet/os's flash.ps1 and
 * flash.sh): 4 KiB blocks, 32768 blocks per group, meta_bg without
 * resize_inode, so growing only writes metadata into the new groups and
 * never moves a block. The image's filesystem is exactly one group; any
 * other layout leaves the filesystem alone, and the handheld grows it at
 * its first boot (gizlet-mount-data).
 *
 * Copyright (C) 2026 Gizlet contributors. GPL-2.0; see LICENSE.
 */
#include "gc.h"

#include <stdlib.h>
#include <string.h>

#define BPG 32768LL
#define PART3 (446 + 2 * 16)

struct gblock {
	long long offset;		/* bytes on the disk */
	unsigned char data[4096];
};

struct glist {
	struct gblock *b;
	size_t n, cap;
};

static uint32_t crc_table[256];

static void make_table(void)
{
	uint32_t i;
	int j;

	for (i = 0; i < 256; i++) {
		uint32_t x = i;

		for (j = 0; j < 8; j++)
			x = (x & 1) ? (x >> 1) ^ 0x82F63B78u : x >> 1;
		crc_table[i] = x;
	}
}

static uint32_t crc(uint32_t c, const unsigned char *b, size_t len)
{
	size_t i;

	for (i = 0; i < len; i++)
		c = crc_table[(c ^ b[i]) & 255] ^ (c >> 8);
	return c;
}

static long long get(const unsigned char *b, int off, int size)
{
	long long r = 0;
	int i;

	for (i = size - 1; i >= 0; i--)
		r = (r << 8) | b[off + i];
	return r;
}

static void put(unsigned char *b, int off, int size, long long v)
{
	int i;

	for (i = 0; i < size; i++)
		b[off + i] = (unsigned char) (v >> (8 * i));
}

/* Groups 0 and 1 and the powers of 3, 5 and 7 below the group count, in
 * the order grown_data takes them. */
static size_t supers(long long groups, long long *out)
{
	static const long long primes[] = { 3, 5, 7 };
	size_t n = 0;
	int i;

	out[n++] = 0;
	out[n++] = 1;
	for (i = 0; i < 3; i++) {
		long long p;

		for (p = primes[i]; p < groups; p *= primes[i])
			out[n++] = p;
	}
	return n;
}

static int contains(const long long *s, size_t n, long long g)
{
	size_t i;

	for (i = 0; i < n; i++)
		if (s[i] == g)
			return 1;
	return 0;
}

static long long overhead(long long g, long long meta, long long itb,
			  const long long *s, size_t ns, long long *hs, long long *gd)
{
	*hs = contains(s, ns, g) ? 1 : 0;
	if (g < meta * 64) {
		*gd = *hs * meta;
	} else {
		long long m = g % 64;

		*gd = (m == 0 || m == 1 || m == 63) ? 1 : 0;
	}
	return *hs + *gd + 2 + itb;
}

static void add(struct glist *l, long long card_block, const unsigned char *from,
		long long index)
{
	if (l->n == l->cap) {
		l->cap = l->cap ? l->cap * 2 : 64;
		l->b = realloc(l->b, l->cap * sizeof(*l->b));
		if (!l->b) {
			fputs("gizlet-card: out of memory\n", stderr);
			exit(1);
		}
	}
	l->b[l->n].offset = card_block * 4096;
	memcpy(l->b[l->n].data, from + index * 4096, 4096);
	l->n++;
}

static int cmp_gblock(const void *a, const void *b)
{
	const struct gblock *x = a, *y = b;

	if (x->offset < y->offset)
		return -1;
	if (x->offset > y->offset)
		return 1;
	return 0;
}

/*
 * Ext4Grow.Blocks: the blocks that grow the filesystem whose first 8 KiB
 * are `head` to fill `sectors` sectors from `start_sector`; none when the
 * layout is not the image's. *new_blocks gets the grown block count.
 */
static void ext4_grow_blocks(const unsigned char *head, long long start_sector,
			     long long sectors, struct glist *list,
			     long long *new_blocks)
{
	unsigned char sb[1024], bitmap[4096], number[4], *gdt, *d, block[4096];
	long long bas, incompat, ro, meta, ipg, isz, itb, part, groups, last, blocks;
	long long desc_blocks, free_add = 0, over_add = 0, hs, gd, g, k;
	long long sup[64], order[64];
	size_t ns, i, no;
	uint32_t seed;

	list->n = 0;
	if (start_sector % 8 != 0)
		return;
	bas = start_sector / 8;
	memcpy(sb, head + 1024, 1024);
	incompat = get(sb, 0x60, 4);
	ro = get(sb, 0x64, 4);
	if (get(sb, 0x38, 2) != 0xEF53 || get(sb, 0x18, 4) != 2 || get(sb, 0x14, 4) != 0)
		return;
	if (get(sb, 0x20, 4) != BPG || get(sb, 0x24, 4) != BPG ||
	    get(sb, 0x04, 4) != BPG || get(sb, 0x150, 4) != 0)
		return;
	if ((get(sb, 0x5C, 4) & 0x210) != 0)
		return;
	if ((incompat & 0x290) != 0x290 || (incompat & ~0x22D2LL) != 0)
		return;
	if ((ro & 0x401) != 0x401 || (ro & 0x210) != 0)
		return;
	if (get(sb, 0xFE, 2) != 64 || get(sb, 0xCE, 2) != 0 || get(sb, 0x3A, 2) != 1)
		return;
	meta = get(sb, 0x104, 4);
	if (meta > 1)
		return;
	ipg = get(sb, 0x28, 4);
	isz = get(sb, 0x58, 2);
	if (ipg <= 0 || ipg >= 65536 || ipg * isz % 4096 != 0)
		return;
	itb = ipg * isz / 4096;
	seed = (incompat & 0x2000) ? (uint32_t) get(sb, 0x270, 4)
				   : crc(0xFFFFFFFFu, sb + 0x68, 16);
	part = sectors / 8;
	groups = (part + BPG - 1) / BPG;
	if (groups <= 1)
		return;
	ns = supers(groups, sup);
	last = part - (groups - 1) * BPG;
	if (last < overhead(groups - 1, meta, itb, sup, ns, &hs, &gd) + 50) {
		groups--;
		last = BPG;
	}
	if (groups <= 1)
		return;
	blocks = (groups - 1) * BPG + last;
	desc_blocks = (groups + 63) / 64;
	gdt = calloc((size_t) desc_blocks, 4096);
	if (!gdt)
		return;
	memcpy(gdt, head + 4096, 64);
	memset(bitmap, 0, sizeof(bitmap));
	for (g = 1; g < groups; g++) {
		long long ov = overhead(g, meta, itb, sup, ns, &hs, &gd);
		long long bb = g * BPG + hs + gd, free_blocks, flags;
		uint32_t csum = 0;
		int at = (int) (g * 64);

		if (g == groups - 1) {
			int j;

			free_blocks = last - ov;
			flags = 1;
			for (j = 0; j < 4096; j++) {
				long long lo = (long long) j * 8, v;

				if (lo + 8 <= ov || lo >= last) {
					v = 255;
				} else if (lo >= ov && lo + 8 <= last) {
					v = 0;
				} else {
					v = 0;
					if (lo + 8 > last)
						v = 255 & ~((1LL << (last - lo)) - 1);
					if (lo < ov)
						v |= (1LL << (ov - lo)) - 1;
				}
				bitmap[j] = (unsigned char) v;
			}
			csum = crc(seed, bitmap, 4096);
		} else {
			free_blocks = BPG - ov;
			flags = 3;
		}
		free_add += free_blocks;
		over_add += ov;
		put(gdt, at, 4, bb);
		put(gdt, at + 4, 4, bb + 1);
		put(gdt, at + 8, 4, bb + 2);
		put(gdt, at + 12, 2, free_blocks);
		put(gdt, at + 14, 2, ipg);
		put(gdt, at + 18, 2, flags);
		put(gdt, at + 24, 2, csum & 0xFFFF);
		put(gdt, at + 28, 2, ipg);
		put(gdt, at + 56, 2, csum >> 16);
		put(number, 0, 4, g);
		put(gdt, at + 30, 2, crc(crc(seed, number, 4), gdt + at, 64) & 0xFFFF);
	}
	for (k = 0; k < desc_blocks; k++) {
		if (k < meta) {
			for (i = 0; i < ns; i++)
				if (sup[i] < groups && sup[i] < meta * 64)
					add(list, bas + sup[i] * BPG + 1 + k, gdt, k);
		} else {
			long long three[3];
			int j;

			three[0] = k * 64;
			three[1] = k * 64 + 1;
			three[2] = k * 64 + 63;
			for (j = 0; j < 3; j++) {
				if (three[j] >= groups)
					continue;
				overhead(three[j], meta, itb, sup, ns, &hs, &gd);
				add(list, bas + three[j] * BPG + hs, gdt, k);
			}
		}
	}
	overhead(groups - 1, meta, itb, sup, ns, &hs, &gd);
	add(list, bas + (groups - 1) * BPG + hs + gd, bitmap, 0);
	d = malloc(1024);
	memcpy(d, sb, 1024);
	put(d, 0x08, 4, get(sb, 0x08, 4) * blocks / BPG);
	put(d, 0x154, 4, 0);
	put(d, 0x04, 4, blocks);
	put(d, 0x150, 4, 0);
	put(d, 0x00, 4, groups * ipg);
	put(d, 0x10, 4, get(sb, 0x10, 4) + (groups - 1) * ipg);
	put(d, 0x0C, 4, get(sb, 0x0C, 4) + free_add);
	put(d, 0x158, 4, 0);
	if (get(sb, 0x248, 4) != 0)
		put(d, 0x248, 4, get(sb, 0x248, 4) + over_add);
	/* Backup superblocks first, the primary last. */
	no = 0;
	for (i = 1; i < ns; i++)
		order[no++] = sup[i];
	order[no++] = 0;
	for (i = 0; i < no; i++) {
		g = order[i];
		if (g >= groups)
			continue;
		put(d, 0x5A, 2, g & 0xFFFF);
		put(d, 0x3FC, 4, crc(0xFFFFFFFFu, d, 1020));
		memset(block, 0, sizeof(block));
		if (g == 0) {
			/* The primary superblock sits 1 KiB into block 0. */
			memcpy(block, head, 4096);
			memcpy(block + 1024, d, 1024);
		} else {
			memcpy(block, d, 1024);
		}
		add(list, bas + g * BPG, block, 0);
	}
	free(d);
	free(gdt);
	*new_blocks = blocks;
}

int op_grow(const cJSON *args, cJSON **result)
{
	unsigned char mbr[512], head[8192];
	long long start, sectors, disk_sectors, new_sectors, blocks, new_blocks = 0;
	struct glist list = { NULL, 0, 0 };
	char uuid[37];
	errcode_t err;
	int last = 1, i, grown = 0;
	static const char hex[] = "0123456789abcdef";

	(void) args;
	if (gc_opt.has_offset && gc_opt.offset)
		return gc_fail("invalid", "grow takes the whole disk, without --offset");
	if (disk_open())
		return -1;
	err = disk_read(0, mbr, sizeof(mbr));
	if (err)
		return gc_fail_ext2(err, "reading the partition table");
	if (mbr[510] != 0x55 || mbr[511] != 0xAA)
		return gc_fail("invalid", "no MBR partition table");
	if (mbr[PART3 + 4] != 0x83)
		return gc_fail("invalid", "partition 3 is not a Linux partition");
	start = get(mbr, PART3 + 8, 4);
	sectors = get(mbr, PART3 + 12, 4);
	if (start <= 0 || sectors <= 0)
		return gc_fail("invalid", "partition 3 is empty");
	for (i = 0; i < 4; i++) {
		const unsigned char *e = mbr + 446 + 16 * i;

		if (i != 2 && e[4] && get(e, 8, 4) > start)
			last = 0;
	}
	err = disk_read(start * 512, head, sizeof(head));
	if (err)
		return gc_fail_ext2(err, "reading the data filesystem");
	if (get(head, 1024 + 0x38, 2) != 0xEF53)
		return gc_fail("invalid", "partition 3 has no ext4 filesystem");
	for (i = 0; i < 16; i++) {
		static const int dash[] = { 4, 6, 8, 10 };
		int j, o = i * 2;

		for (j = 0; j < 4; j++)
			if (i >= dash[j])
				o++;
		if (i == 4 || i == 6 || i == 8 || i == 10)
			uuid[o - 1] = '-';
		uuid[o] = hex[head[1024 + 0x68 + i] >> 4];
		uuid[o + 1] = hex[head[1024 + 0x68 + i] & 15];
	}
	uuid[36] = 0;
	if (!gc_opt.any_uuid && strcmp(uuid, GC_DATA_UUID))
		return gc_fail("invalid", "not a Gizlet data filesystem (UUID %s)", uuid);
	blocks = get(head, 1024 + 0x04, 4) |
		 ((get(head, 1024 + 0x60, 4) & 0x80) ? get(head, 1024 + 0x150, 4) << 32 : 0);
	disk_sectors = disk_size() / 512;
	new_sectors = disk_sectors / 2048 * 2048 - start;
	if (start + new_sectors > 0xFFFFFFFFLL)
		new_sectors = 0xFFFFFFFFLL - start;
	if (last && disk_sectors - (start + sectors) > 2048 && new_sectors > sectors) {
		if (!disk_writable())
			return gc_fail("forbidden", "the card is read-only");
		make_table();
		ext4_grow_blocks(head, start, new_sectors, &list, &new_blocks);
		put(mbr, PART3 + 12, 4, new_sectors);
		disk_set_window(0, 0);
		/* Partition first: a partition larger than its filesystem is
		 * grown by the handheld, the other way round does not mount. */
		err = disk_write(0, mbr, sizeof(mbr));
		if (!err)
			err = disk_sync();
		for (i = 0; !err && (size_t) i < list.n; i++) {
			if ((size_t) i == list.n - 1)
				err = disk_sync();
			if (!err)
				err = disk_write(list.b[i].offset, list.b[i].data, 4096);
		}
		if (!err)
			err = disk_sync();
		if (!err) {
			unsigned char check_mbr[512], check_blk[4096];

			err = disk_read(0, check_mbr, sizeof(check_mbr));
			if (!err && memcmp(check_mbr, mbr, sizeof(check_mbr)) != 0) {
				free(list.b);
				return gc_fail_verify(0,
					"the card did not keep what was written at byte 0; it may be failing or have fake capacity");
			}
			if (!err && list.n > 1)
				qsort(list.b, list.n, sizeof(*list.b), cmp_gblock);
			for (i = 0; !err && (size_t) i < list.n; i++) {
				err = disk_read(list.b[i].offset, check_blk, sizeof(check_blk));
				if (!err && memcmp(check_blk, list.b[i].data, sizeof(check_blk)) != 0) {
					long long bad = list.b[i].offset;

					free(list.b);
					return gc_fail_verify(bad,
						"the card did not keep what was written at byte %lld; it may be failing or have fake capacity",
						bad);
				}
			}
		}
		free(list.b);
		if (err)
			return gc_fail_ext2(err, "growing the data partition");
		grown = 1;
		sectors = new_sectors;
		if (new_blocks)
			blocks = new_blocks;
	}
	*result = cJSON_CreateObject();
	cJSON_AddBoolToObject(*result, "grown", grown);
	cJSON_AddItemToObject(*result, "sectors", gc_num(sectors));
	cJSON_AddItemToObject(*result, "blocks", gc_num(blocks));
	return 0;
}
