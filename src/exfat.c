/*
 * gizlet-card: minimal, spec-compliant exFAT formatter for TF1 partition 4
 * (storage-v2 GIZLETDATA with empty root apps/ and shared/ directories).
 *
 * Implements the Microsoft exFAT File System Specification (512-byte sectors,
 * single FAT, standard 5836-byte compressed Up-case table with checksum
 * 0xE619D30D, Main + Backup Boot Regions, and empty root apps/ and shared/
 * subdirectories). Writes go through disk_write() so raw disk bounce
 * buffering, read-only guards, and test hooks apply uniformly.
 *
 * Copyright (C) 2026 Gizlet contributors. GPL-2.0; see LICENSE.
 */
#include "gc.h"

#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#define EXFAT_UPCASE_BYTES 5836u
#define EXFAT_FAT_CHUNK_SECTORS 2048LL	/* 1 MiB write buffer */

static void put16(unsigned char *p, uint16_t v)
{
	p[0] = (unsigned char) (v & 0xFFu);
	p[1] = (unsigned char) ((v >> 8) & 0xFFu);
}

static void put32(unsigned char *p, uint32_t v)
{
	p[0] = (unsigned char) (v & 0xFFu);
	p[1] = (unsigned char) ((v >> 8) & 0xFFu);
	p[2] = (unsigned char) ((v >> 16) & 0xFFu);
	p[3] = (unsigned char) ((v >> 24) & 0xFFu);
}

static void put64(unsigned char *p, uint64_t v)
{
	put32(p, (uint32_t) (v & 0xFFFFFFFFULL));
	put32(p + 4, (uint32_t) (v >> 32));
}

/*
 * Standard Microsoft exFAT compressed Up-case Table (5836 bytes, TableChecksum
 * 0xE619D30D), represented compactly as the 4 identity-skip ranges and 119
 * case-mapping runs.
 */
struct upcase_skip {
	uint16_t start;
	uint16_t count;
};

struct upcase_rule {
	uint16_t start;
	uint16_t end;
	uint8_t step;
	int16_t delta;
};

static const struct upcase_skip upcase_skips[] = {
	{ 0x0587, 6134 },
	{ 0x2185, 843 },
	{ 0x24EA, 1862 },
	{ 0x2D26, 53787 },
};

static const struct upcase_rule upcase_rules[] = {
	{ 0x0061, 0x007A, 1, -32 }, { 0x00E0, 0x00F6, 1, -32 }, { 0x00F8, 0x00FE, 1, -32 },
	{ 0x00FF, 0x00FF, 1, 121 }, { 0x0101, 0x012F, 2, -1 }, { 0x0133, 0x0137, 2, -1 },
	{ 0x013A, 0x0148, 2, -1 }, { 0x014B, 0x0177, 2, -1 }, { 0x017A, 0x017E, 2, -1 },
	{ 0x0180, 0x0180, 1, 195 }, { 0x0183, 0x0185, 2, -1 }, { 0x0188, 0x0188, 1, -1 },
	{ 0x018C, 0x018C, 1, -1 }, { 0x0192, 0x0192, 1, -1 }, { 0x0195, 0x0195, 1, 97 },
	{ 0x0199, 0x0199, 1, -1 }, { 0x019A, 0x019A, 1, 163 }, { 0x019E, 0x019E, 1, 130 },
	{ 0x01A1, 0x01A5, 2, -1 }, { 0x01A8, 0x01A8, 1, -1 }, { 0x01AD, 0x01AD, 1, -1 },
	{ 0x01B0, 0x01B0, 1, -1 }, { 0x01B4, 0x01B6, 2, -1 }, { 0x01B9, 0x01B9, 1, -1 },
	{ 0x01BD, 0x01BD, 1, -1 }, { 0x01BF, 0x01BF, 1, 56 }, { 0x01C6, 0x01C6, 1, -2 },
	{ 0x01C9, 0x01C9, 1, -2 }, { 0x01CC, 0x01CC, 1, -2 }, { 0x01CE, 0x01DC, 2, -1 },
	{ 0x01DD, 0x01DD, 1, -79 }, { 0x01DF, 0x01EF, 2, -1 }, { 0x01F3, 0x01F3, 1, -2 },
	{ 0x01F5, 0x01F5, 1, -1 }, { 0x01F9, 0x021F, 2, -1 }, { 0x0223, 0x0233, 2, -1 },
	{ 0x023A, 0x023A, 1, 10795 }, { 0x023C, 0x023C, 1, -1 }, { 0x023E, 0x023E, 1, 10792 },
	{ 0x0242, 0x0242, 1, -1 }, { 0x0247, 0x024F, 2, -1 }, { 0x0253, 0x0253, 1, -210 },
	{ 0x0254, 0x0254, 1, -206 }, { 0x0256, 0x0257, 1, -205 }, { 0x0259, 0x0259, 1, -202 },
	{ 0x025B, 0x025B, 1, -203 }, { 0x0260, 0x0260, 1, -205 }, { 0x0263, 0x0263, 1, -207 },
	{ 0x0268, 0x0268, 1, -209 }, { 0x0269, 0x0269, 1, -211 }, { 0x026B, 0x026B, 1, 10743 },
	{ 0x026F, 0x026F, 1, -211 }, { 0x0272, 0x0272, 1, -213 }, { 0x0275, 0x0275, 1, -214 },
	{ 0x027D, 0x027D, 1, 10727 }, { 0x0280, 0x0280, 1, -218 }, { 0x0283, 0x0283, 1, -218 },
	{ 0x0288, 0x0288, 1, -218 }, { 0x0289, 0x0289, 1, -69 }, { 0x028A, 0x028B, 1, -217 },
	{ 0x028C, 0x028C, 1, -71 }, { 0x0292, 0x0292, 1, -219 }, { 0x037B, 0x037D, 1, 130 },
	{ 0x03AC, 0x03AC, 1, -38 }, { 0x03AD, 0x03AF, 1, -37 }, { 0x03B1, 0x03C1, 1, -32 },
	{ 0x03C2, 0x03C2, 1, -31 }, { 0x03C3, 0x03CB, 1, -32 }, { 0x03CC, 0x03CC, 1, -64 },
	{ 0x03CD, 0x03CE, 1, -63 }, { 0x03D9, 0x03EF, 2, -1 }, { 0x03F2, 0x03F2, 1, 7 },
	{ 0x03F8, 0x03F8, 1, -1 }, { 0x03FB, 0x03FB, 1, -1 }, { 0x0430, 0x044F, 1, -32 },
	{ 0x0450, 0x045F, 1, -80 }, { 0x0461, 0x0481, 2, -1 }, { 0x048B, 0x04BF, 2, -1 },
	{ 0x04C2, 0x04CE, 2, -1 }, { 0x04CF, 0x04CF, 1, -15 }, { 0x04D1, 0x0513, 2, -1 },
	{ 0x0561, 0x0586, 1, -48 }, { 0x1D7D, 0x1D7D, 1, 3814 }, { 0x1E01, 0x1E95, 2, -1 },
	{ 0x1EA1, 0x1EF9, 2, -1 }, { 0x1F00, 0x1F07, 1, 8 }, { 0x1F10, 0x1F15, 1, 8 },
	{ 0x1F20, 0x1F27, 1, 8 }, { 0x1F30, 0x1F37, 1, 8 }, { 0x1F40, 0x1F45, 1, 8 },
	{ 0x1F51, 0x1F57, 2, 8 }, { 0x1F60, 0x1F67, 1, 8 }, { 0x1F70, 0x1F71, 1, 74 },
	{ 0x1F72, 0x1F75, 1, 86 }, { 0x1F76, 0x1F77, 1, 100 }, { 0x1F78, 0x1F79, 1, 128 },
	{ 0x1F7A, 0x1F7B, 1, 112 }, { 0x1F7C, 0x1F7D, 1, 126 }, { 0x1F80, 0x1F87, 1, 8 },
	{ 0x1F90, 0x1F97, 1, 8 }, { 0x1FA0, 0x1FA7, 1, 8 }, { 0x1FB0, 0x1FB1, 1, 8 },
	{ 0x1FB3, 0x1FB3, 1, 9 }, { 0x1FCC, 0x1FCC, 1, -9 }, { 0x1FD0, 0x1FD1, 1, 8 },
	{ 0x1FE0, 0x1FE1, 1, 8 }, { 0x1FE5, 0x1FE5, 1, 7 }, { 0x1FFC, 0x1FFC, 1, -9 },
	{ 0x214E, 0x214E, 1, -28 }, { 0x2170, 0x217F, 1, -16 }, { 0x2184, 0x2184, 1, -1 },
	{ 0x24D0, 0x24E9, 1, -26 }, { 0x2C30, 0x2C5E, 1, -48 }, { 0x2C61, 0x2C61, 1, -1 },
	{ 0x2C68, 0x2C6C, 2, -1 }, { 0x2C76, 0x2C76, 1, -1 }, { 0x2C81, 0x2CE3, 2, -1 },
	{ 0x2D00, 0x2D25, 1, -7264 }, { 0xFF41, 0xFF5A, 1, -32 },
};

static uint32_t exfat_table_checksum(const unsigned char *data, size_t len)
{
	uint32_t sum = 0;
	size_t i;

	for (i = 0; i < len; i++)
		sum = ((sum & 1u) ? 0x80000000u : 0u) + (sum >> 1) + data[i];
	return sum;
}

static uint32_t exfat_boot_checksum(const unsigned char *sectors, size_t len)
{
	uint32_t sum = 0;
	size_t i;

	for (i = 0; i < len; i++) {
		if (i == 106 || i == 107 || i == 112)
			continue;
		sum = ((sum & 1u) ? 0x80000000u : 0u) + (sum >> 1) + sectors[i];
	}
	return sum;
}

static uint16_t exfat_entry_set_checksum(const unsigned char *set, size_t len)
{
	uint16_t sum = 0;
	size_t i;

	for (i = 0; i < len; i++) {
		if (i == 2 || i == 3)
			continue;
		sum = (uint16_t) (((sum & 1u) ? 0x8000u : 0u) + (sum >> 1) + set[i]);
	}
	return sum;
}

static uint16_t exfat_ascii_name_hash(const char *name, size_t len)
{
	uint16_t hash = 0;
	size_t i;

	for (i = 0; i < len; i++) {
		unsigned char c = (unsigned char) name[i];

		if (c >= 'a' && c <= 'z')
			c = (unsigned char) (c - 32);
		hash = (uint16_t) (((hash & 1u) ? 0x8000u : 0u) + (hash >> 1) + c);
		hash = (uint16_t) (((hash & 1u) ? 0x8000u : 0u) + (hash >> 1));
	}
	return hash;
}

/* Build the exact 5836-byte canonical exFAT compressed Up-case table. */
static uint32_t build_upcase_table(unsigned char out[EXFAT_UPCASE_BYTES])
{
	uint16_t *map = gc_xmalloc(65536 * sizeof(*map));
	size_t i, si = 0, pos = 0;
	unsigned long cp;

	for (cp = 0; cp < 65536; cp++)
		map[cp] = (uint16_t) cp;
	for (i = 0; i < sizeof(upcase_rules) / sizeof(upcase_rules[0]); i++) {
		unsigned long c;

		for (c = upcase_rules[i].start; c <= upcase_rules[i].end;
		     c += upcase_rules[i].step)
			map[c] = (uint16_t) ((long) c + upcase_rules[i].delta);
	}
	for (cp = 0; cp < 65536; ) {
		if (si < sizeof(upcase_skips) / sizeof(upcase_skips[0]) &&
		    cp == upcase_skips[si].start) {
			put16(out + pos, 0xFFFFu);
			put16(out + pos + 2, upcase_skips[si].count);
			pos += 4;
			cp += upcase_skips[si].count;
			si++;
		} else {
			put16(out + pos, map[cp]);
			pos += 2;
			cp++;
		}
	}
	free(map);
	return exfat_table_checksum(out, EXFAT_UPCASE_BYTES);
}

/* Convert UTC Unix timestamp to exFAT DOS timestamp + 10ms increment. */
static void unix_to_dos_time(long long sec, long nsec,
			     uint32_t *dos_dt, unsigned char *cs10)
{
	long long days, rem, z, era, doe, yoe, y, doy, mp, d, m;
	unsigned hour, min, s;

	if (sec < 315532800LL) {	/* 1980-01-01 00:00:00 UTC */
		sec = 315532800LL;
		nsec = 0;
	}
	days = sec / 86400LL;
	rem = sec % 86400LL;
	if (rem < 0) {
		rem += 86400LL;
		days--;
	}
	hour = (unsigned) (rem / 3600);
	min = (unsigned) ((rem % 3600) / 60);
	s = (unsigned) (rem % 60);
	z = days + 719468LL;
	era = (z >= 0 ? z : z - 146096LL) / 146097LL;
	doe = z - era * 146097LL;
	yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	y = yoe + era * 400;
	doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	mp = (5 * doy + 2) / 153;
	d = doy - (153 * mp + 2) / 5 + 1;
	m = mp + (mp < 10 ? 3 : -9);
	y += (m <= 2);
	if (y > 2107) {
		y = 2107;
		m = 12;
		d = 31;
		hour = 23;
		min = 59;
		s = 59;
		nsec = 990000000L;
	}
	*dos_dt = ((uint32_t) (y - 1980) << 25) |
		  ((uint32_t) m << 21) |
		  ((uint32_t) d << 16) |
		  ((uint32_t) hour << 11) |
		  ((uint32_t) min << 5) |
		  ((uint32_t) (s / 2));
	*cs10 = (unsigned char) ((s & 1u) * 100u +
		(nsec >= 0 && nsec < 1000000000L ? (unsigned) (nsec / 10000000L) : 0u));
}

/* Generate a unique, non-zero 32-bit volume serial number without adding
 * extra OS library imports. */
static uint32_t generate_volume_serial(long long start_sector,
				       long long volume_sectors,
				       const unsigned char mbr_seed[512])
{
	struct sha256 h;
	unsigned char digest[32];
	long long sec;
	long nsec;
	uint32_t serial;

	sha256_init(&h);
	gc_now(&sec, &nsec);
	sha256_update(&h, &sec, sizeof(sec));
	sha256_update(&h, &nsec, sizeof(nsec));
	sha256_update(&h, &start_sector, sizeof(start_sector));
	sha256_update(&h, &volume_sectors, sizeof(volume_sectors));
	if (mbr_seed)
		sha256_update(&h, mbr_seed, 512);
#ifdef _WIN32
	{
		LARGE_INTEGER qpc;
		DWORD pid = GetCurrentProcessId();
		ULONGLONG tick = GetTickCount64();

		QueryPerformanceCounter(&qpc);
		sha256_update(&h, &qpc, sizeof(qpc));
		sha256_update(&h, &pid, sizeof(pid));
		sha256_update(&h, &tick, sizeof(tick));
	}
#else
	{
		unsigned char rnd[16];
		pid_t pid = getpid();
		int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);

		sha256_update(&h, &pid, sizeof(pid));
		if (fd >= 0) {
			ssize_t got = read(fd, rnd, sizeof(rnd));

			if (got > 0)
				sha256_update(&h, rnd, (size_t) got);
			close(fd);
		}
	}
#endif
	sha256_final(&h, digest);
	serial = (uint32_t) digest[0] | ((uint32_t) digest[1] << 8) |
		 ((uint32_t) digest[2] << 16) | ((uint32_t) digest[3] << 24);
	return serial ? serial : 1u;
}

/* Encode a 3-entry (96-byte) exFAT directory entry set for a short ASCII
 * subdirectory (name length <= 15) occupying one cluster with NoFatChain. */
static void encode_subdir_entry(unsigned char dst[96], const char *name,
				uint32_t first_cluster, uint64_t cluster_bytes,
				uint32_t dos_dt, unsigned char cs10)
{
	size_t nlen = strlen(name), i;
	uint16_t csum;

	memset(dst, 0, 96);
	/* 0x85: File Directory Entry */
	dst[0] = 0x85;
	dst[1] = 2;				/* SecondaryCount: 0xC0 + 0xC1 */
	put16(dst + 4, 0x0010u);		/* FileAttributes: Directory */
	put32(dst + 8, dos_dt);			/* CreateTimestamp */
	put32(dst + 12, dos_dt);		/* LastModifiedTimestamp */
	put32(dst + 16, dos_dt);		/* LastAccessedTimestamp */
	dst[20] = cs10;				/* Create10msIncrement */
	dst[21] = cs10;				/* LastModified10msIncrement */
	dst[22] = 0x80;				/* CreateUtcOffset: UTC+0 valid */
	dst[23] = 0x80;				/* LastModifiedUtcOffset */
	dst[24] = 0x80;				/* LastAccessedUtcOffset */

	/* 0xC0: Stream Extension Directory Entry */
	dst[32 + 0] = 0xC0;
	dst[32 + 1] = 0x03;			/* AllocationPossible | NoFatChain */
	dst[32 + 3] = (unsigned char) nlen;	/* NameLength */
	put16(dst + 32 + 4, exfat_ascii_name_hash(name, nlen));
	put64(dst + 32 + 8, cluster_bytes);	/* ValidDataLength */
	put32(dst + 32 + 20, first_cluster);	/* FirstCluster */
	put64(dst + 32 + 24, cluster_bytes);	/* DataLength */

	/* 0xC1: File Name Directory Entry */
	dst[64 + 0] = 0xC1;
	dst[64 + 1] = 0x00;			/* GeneralSecondaryFlags */
	for (i = 0; i < nlen && i < 15; i++)
		put16(dst + 64 + 2 + 2 * i, (uint16_t) (unsigned char) name[i]);

	csum = exfat_entry_set_checksum(dst, 96);
	put16(dst + 2, csum);
}

static int verify_region(long long offset, const unsigned char *expected, size_t len)
{
	unsigned char *actual = gc_xmalloc(len);
	errcode_t err;

	err = disk_read(offset, actual, len);
	if (err) {
		free(actual);
		return gc_fail_ext2(err, "verifying the exFAT partition");
	}
	if (memcmp(actual, expected, len) != 0) {
		size_t i;
		long long bad = offset;

		for (i = 0; i < len; i++) {
			if (actual[i] != expected[i]) {
				bad = offset + (long long) (i / 512 * 512);
				break;
			}
		}
		free(actual);
		return gc_fail_verify(bad,
			"the card did not keep what was written at byte %lld; it may be failing or have fake capacity",
			bad);
	}
	free(actual);
	return 0;
}

int exfat_format(long long start_sector, long long volume_sectors,
		 const char *label, const unsigned char mbr_seed[512])
{
	unsigned spc_shift;
	long long spc, cluster_bytes, boundary, fat_offset, raw_fat, fat_length;
	long long heap_offset, cluster_count;
	unsigned long long bitmap_bytes;
	uint32_t bitmap_clusters, upcase_clusters;
	uint32_t bitmap_cluster, upcase_cluster, root_cluster;
	uint32_t apps_cluster, shared_cluster, used_clusters;
	uint32_t upcase_csum, boot_csum, serial, dos_dt, c;
	unsigned char cs10;
	long long sec;
	long nsec;
	unsigned char boot_region[12 * 512];
	unsigned char upcase_data[EXFAT_UPCASE_BYTES];
	unsigned char fat_head[512], zero_sec[512];
	unsigned char bitmap_head[512], upcase_head[512], root_head[512];
	unsigned char *buf = NULL;
	size_t buf_len, label_len, i;
	long long part_off = start_sector * 512LL;
	long long fat_off_bytes, heap_off_bytes, done;
	errcode_t err = 0;

	if (start_sector <= 0 || volume_sectors < EXFAT_MIN_SECTORS)
		return gc_fail("invalid", "exFAT partition is too small");
	if (!label || !*label || strlen(label) > 11)
		return gc_fail("invalid", "invalid exFAT volume label");
	label_len = strlen(label);

	/* Standard SD / Microsoft cluster sizes for 512-byte sectors. */
	if (volume_sectors < 524288LL)		/* < 256 MiB: 4 KiB */
		spc_shift = 3;
	else if (volume_sectors < 67108864LL)	/* < 32 GiB: 32 KiB */
		spc_shift = 6;
	else					/* >= 32 GiB: 128 KiB */
		spc_shift = 8;

	spc = 1LL << spc_shift;
	cluster_bytes = spc * 512LL;
	boundary = volume_sectors >= 65536LL ? 2048LL : 128LL;

	fat_offset = boundary;
	{
		long long est_clusters = (volume_sectors - fat_offset) / spc;

		raw_fat = (est_clusters + 2 + 127) / 128;
		fat_length = ((raw_fat + boundary - 1) / boundary) * boundary;
	}
	heap_offset = fat_offset + fat_length;
	if (heap_offset >= volume_sectors)
		return gc_fail("no_space", "not enough space for exFAT metadata");
	cluster_count = (volume_sectors - heap_offset) / spc;
	if (cluster_count < 64 || cluster_count > 0xFFFFFFF5LL)
		return gc_fail("invalid", "exFAT cluster count %lld out of range",
			       cluster_count);
	if (fat_length * 128LL < cluster_count + 2)
		return gc_fail("invalid", "exFAT FAT length calculation overflow");

	bitmap_bytes = ((unsigned long long) cluster_count + 7ULL) / 8ULL;
	bitmap_clusters = (uint32_t) ((bitmap_bytes + (unsigned long long) cluster_bytes - 1ULL) /
				      (unsigned long long) cluster_bytes);
	upcase_clusters = (uint32_t) ((EXFAT_UPCASE_BYTES + (unsigned long long) cluster_bytes - 1ULL) /
				      (unsigned long long) cluster_bytes);
	bitmap_cluster = 2u;
	upcase_cluster = bitmap_cluster + bitmap_clusters;
	root_cluster = upcase_cluster + upcase_clusters;
	apps_cluster = root_cluster + 1u;
	shared_cluster = apps_cluster + 1u;
	used_clusters = bitmap_clusters + upcase_clusters + 3u;
	if ((long long) used_clusters + 16 > cluster_count)
		return gc_fail("no_space", "not enough clusters for exFAT system files");

	upcase_csum = build_upcase_table(upcase_data);
	gc_now(&sec, &nsec);
	unix_to_dos_time(sec, nsec, &dos_dt, &cs10);
	serial = generate_volume_serial(start_sector, volume_sectors, mbr_seed);
	memset(zero_sec, 0, sizeof(zero_sec));

	/* Allocate one reusable working buffer (at least 1 MiB and >= cluster_bytes). */
	buf_len = (size_t) (EXFAT_FAT_CHUNK_SECTORS * 512LL);
	if ((size_t) cluster_bytes > buf_len)
		buf_len = (size_t) cluster_bytes;
	buf = calloc(1, buf_len);
	if (!buf)
		return gc_fail("io", "out of memory");

	/* 1. Write FAT region (first chunk has FAT chains, rest zeroed). */
	fat_off_bytes = part_off + fat_offset * 512LL;
	put32(buf + 0, 0xFFFFFFF8u);
	put32(buf + 4, 0xFFFFFFFFu);
	for (c = 0; c < bitmap_clusters; c++) {
		uint32_t cur = bitmap_cluster + c;
		uint32_t next = (c + 1 < bitmap_clusters) ? (cur + 1u) : 0xFFFFFFFFu;

		put32(buf + (size_t) cur * 4u, next);
	}
	for (c = 0; c < upcase_clusters; c++) {
		uint32_t cur = upcase_cluster + c;
		uint32_t next = (c + 1 < upcase_clusters) ? (cur + 1u) : 0xFFFFFFFFu;

		put32(buf + (size_t) cur * 4u, next);
	}
	put32(buf + (size_t) root_cluster * 4u, 0xFFFFFFFFu);
	/* apps_cluster and shared_cluster use NoFatChain=1, so their FAT entries stay 0. */
	memcpy(fat_head, buf, sizeof(fat_head));

	for (done = 0; !err && done < fat_length; ) {
		long long chunk_sec = fat_length - done;

		if (chunk_sec > EXFAT_FAT_CHUNK_SECTORS)
			chunk_sec = EXFAT_FAT_CHUNK_SECTORS;
		err = disk_write(fat_off_bytes + done * 512LL, buf,
				 (size_t) (chunk_sec * 512LL));
		if (done == 0)
			memset(buf, 0, (size_t) (root_cluster + 2u) * 4u);
		done += chunk_sec;
	}
	if (err) {
		free(buf);
		return gc_fail_ext2(err, "writing the exFAT FAT");
	}

	/* 2. Write Allocation Bitmap clusters. */
	heap_off_bytes = part_off + heap_offset * 512LL;
	for (c = 0; c < used_clusters; c++)
		buf[c / 8u] |= (unsigned char) (1u << (c % 8u));
	memcpy(bitmap_head, buf, sizeof(bitmap_head));
	for (c = 0; !err && c < bitmap_clusters; c++) {
		err = disk_write(heap_off_bytes + (long long) c * cluster_bytes,
				 buf, (size_t) cluster_bytes);
		if (c == 0)
			memset(buf, 0, (used_clusters + 7u) / 8u);
	}
	if (err) {
		free(buf);
		return gc_fail_ext2(err, "writing the exFAT allocation bitmap");
	}

	/* 3. Write Up-case Table clusters. */
	{
		size_t up_rem = EXFAT_UPCASE_BYTES, up_off = 0;

		memcpy(upcase_head, upcase_data, sizeof(upcase_head));
		for (c = 0; !err && c < upcase_clusters; c++) {
			size_t n = up_rem < (size_t) cluster_bytes ? up_rem : (size_t) cluster_bytes;

			memset(buf, 0, (size_t) cluster_bytes);
			if (n) {
				memcpy(buf, upcase_data + up_off, n);
				up_off += n;
				up_rem -= n;
			}
			err = disk_write(heap_off_bytes +
					 (long long) (upcase_cluster - 2u + c) * cluster_bytes,
					 buf, (size_t) cluster_bytes);
		}
		if (err) {
			free(buf);
			return gc_fail_ext2(err, "writing the exFAT up-case table");
		}
	}

	/* 4. Write Root Directory cluster: label + bitmap + upcase + apps/ + shared/. */
	memset(buf, 0, (size_t) cluster_bytes);
	/* Entry 0: Volume Label (0x83) */
	buf[0] = 0x83;
	buf[1] = (unsigned char) label_len;
	for (i = 0; i < label_len; i++)
		put16(buf + 2 + 2 * i, (uint16_t) (unsigned char) label[i]);
	/* Entry 1: Allocation Bitmap (0x81) */
	buf[32 + 0] = 0x81;
	buf[32 + 1] = 0x00;
	put32(buf + 32 + 20, bitmap_cluster);
	put64(buf + 32 + 24, bitmap_bytes);
	/* Entry 2: Up-case Table (0x82) */
	buf[64 + 0] = 0x82;
	put32(buf + 64 + 4, upcase_csum);
	put32(buf + 64 + 20, upcase_cluster);
	put64(buf + 64 + 24, EXFAT_UPCASE_BYTES);
	/* Entries 3..5: apps/ */
	encode_subdir_entry(buf + 96, "apps", apps_cluster,
			    (uint64_t) cluster_bytes, dos_dt, cs10);
	/* Entries 6..8: shared/ */
	encode_subdir_entry(buf + 192, "shared", shared_cluster,
			    (uint64_t) cluster_bytes, dos_dt, cs10);
	memcpy(root_head, buf, sizeof(root_head));

	err = disk_write(heap_off_bytes + (long long) (root_cluster - 2u) * cluster_bytes,
			 buf, (size_t) cluster_bytes);
	if (err) {
		free(buf);
		return gc_fail_ext2(err, "writing the exFAT root directory");
	}

	/* 5. Write empty apps/ and shared/ directory clusters (all zeros). */
	memset(buf, 0, (size_t) cluster_bytes);
	err = disk_write(heap_off_bytes + (long long) (apps_cluster - 2u) * cluster_bytes,
			 buf, (size_t) cluster_bytes);
	if (!err)
		err = disk_write(heap_off_bytes + (long long) (shared_cluster - 2u) * cluster_bytes,
				 buf, (size_t) cluster_bytes);
	free(buf);
	if (err)
		return gc_fail_ext2(err, "writing the exFAT directories");

	/* 6. Build and write Main Boot Region (sectors 0..11) and Backup (12..23). */
	memset(boot_region, 0, sizeof(boot_region));
	boot_region[0] = 0xEB;
	boot_region[1] = 0x76;
	boot_region[2] = 0x90;
	memcpy(boot_region + 3, "EXFAT   ", 8);
	put64(boot_region + 64, (uint64_t) start_sector);	/* PartitionOffset */
	put64(boot_region + 72, (uint64_t) volume_sectors);	/* VolumeLength */
	put32(boot_region + 80, (uint32_t) fat_offset);		/* FatOffset */
	put32(boot_region + 84, (uint32_t) fat_length);		/* FatLength */
	put32(boot_region + 88, (uint32_t) heap_offset);	/* ClusterHeapOffset */
	put32(boot_region + 92, (uint32_t) cluster_count);	/* ClusterCount */
	put32(boot_region + 96, root_cluster);			/* FirstClusterOfRootDirectory */
	put32(boot_region + 100, serial);			/* VolumeSerialNumber */
	put16(boot_region + 104, 0x0100u);			/* FileSystemRevision 1.00 */
	put16(boot_region + 106, 0x0000u);			/* VolumeFlags */
	boot_region[108] = 9;					/* BytesPerSectorShift (512) */
	boot_region[109] = (unsigned char) spc_shift;		/* SectorsPerClusterShift */
	boot_region[110] = 1;					/* NumberOfFats */
	boot_region[111] = 0x80;				/* DriveSelect */
	boot_region[112] = (unsigned char) (((unsigned long long) used_clusters * 100ULL) /
					    (unsigned long long) cluster_count);
	boot_region[510] = 0x55;
	boot_region[511] = 0xAA;

	/* Sectors 1..8: Extended Boot Sectors with trailing 0xAA550000 signature. */
	for (i = 1; i <= 8; i++) {
		boot_region[i * 512 + 510] = 0x55;
		boot_region[i * 512 + 511] = 0xAA;
	}
	/* Sectors 9 (OEM params) and 10 (reserved) remain zero. */
	/* Sector 11: BootChecksum repeated 128 times. */
	boot_csum = exfat_boot_checksum(boot_region, 11 * 512);
	for (i = 0; i < 128; i++)
		put32(boot_region + 11 * 512 + i * 4, boot_csum);

	err = disk_write(part_off, boot_region, sizeof(boot_region));
	if (!err)
		err = disk_write(part_off + 12LL * 512LL, boot_region, sizeof(boot_region));
	if (!err)
		err = disk_sync();
	if (err)
		return gc_fail_ext2(err, "writing the exFAT boot regions");

	/* 7. Read-back verify every metadata region in ascending offset order. */
	if (verify_region(part_off, boot_region, sizeof(boot_region)))
		return -1;
	if (verify_region(part_off + 12LL * 512LL, boot_region, sizeof(boot_region)))
		return -1;
	if (verify_region(fat_off_bytes, fat_head, sizeof(fat_head)))
		return -1;
	if (verify_region(fat_off_bytes + (fat_length - 1) * 512LL, zero_sec, sizeof(zero_sec)))
		return -1;
	if (verify_region(heap_off_bytes, bitmap_head, sizeof(bitmap_head)))
		return -1;
	if (verify_region(heap_off_bytes + (long long) (upcase_cluster - 2u) * cluster_bytes,
			  upcase_head, sizeof(upcase_head)))
		return -1;
	if (verify_region(heap_off_bytes + (long long) (root_cluster - 2u) * cluster_bytes,
			  root_head, sizeof(root_head)))
		return -1;
	if (verify_region(heap_off_bytes + (long long) (apps_cluster - 2u) * cluster_bytes,
			  zero_sec, sizeof(zero_sec)))
		return -1;
	if (verify_region(heap_off_bytes + (long long) (shared_cluster - 2u) * cluster_bytes,
			  zero_sec, sizeof(zero_sec)))
		return -1;
	return 0;
}
