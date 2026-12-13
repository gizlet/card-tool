/*
 * gizlet-card: the card (an image file, a disk, a descriptor or an
 * inherited Windows handle) and the libext2fs io_manager that reads and
 * writes the filesystem on it.
 *
 * Raw disks (/dev/rdiskN, \\.\PhysicalDriveN) only accept transfers that
 * start and end on sector boundaries, so every transfer to a device goes
 * through a sector-aligned bounce buffer. The io_manager keeps a
 * write-through block cache: everything written reaches the card at once,
 * in the order libext2fs writes it.
 *
 * Copyright (C) 2026 Gizlet contributors. GPL-2.0; see LICENSE.
 */
#include "gc.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#include <winioctl.h>
#else
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/disk.h>
#endif
#ifdef __linux__
#include <linux/fs.h>
#endif
#endif

#define BOUNCE_SIZE (1u << 20)

static struct {
	int is_open;
	int writable;
#ifdef _WIN32
	HANDLE h, event;
#else
	int fd;
	int own_fd;
#endif
	long long size;
	unsigned align;			/* 1 for files, the sector size for devices */
	long long base, limit;
	unsigned char *bounce;
	unsigned long long bytes_read, bytes_written;
} d;

int disk_is_open(void)
{
	return d.is_open;
}

int disk_writable(void)
{
	return d.writable;
}

long long disk_size(void)
{
	return d.size;
}

void disk_set_window(long long base, long long limit)
{
	d.base = base;
	d.limit = limit;
}

static unsigned char *alloc_bounce(void)
{
#ifdef _WIN32
	return VirtualAlloc(NULL, BOUNCE_SIZE, MEM_COMMIT | MEM_RESERVE,
			    PAGE_READWRITE);
#else
	void *p = NULL;

	if (posix_memalign(&p, 4096, BOUNCE_SIZE))
		return NULL;
	return p;
#endif
}

#ifdef _WIN32

static wchar_t *widen(const char *s)
{
	int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, NULL, 0);
	wchar_t *w;

	if (n <= 0)
		return NULL;
	w = gc_xmalloc(n * sizeof(wchar_t));
	MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, w, n);
	return w;
}

static int win_error_fail(DWORD e, const char *what)
{
	const char *code = "io";

	switch (e) {
	case ERROR_FILE_NOT_FOUND:
	case ERROR_PATH_NOT_FOUND:
		code = "not_found";
		break;
	case ERROR_ACCESS_DENIED:
	case ERROR_SHARING_VIOLATION:
	case ERROR_WRITE_PROTECT:
		code = "forbidden";
		break;
	default:
		break;
	}
	return gc_fail(code, "%s: Windows error %lu", what, (unsigned long) e);
}

/* NtQueryObject's ObjectBasicInformation, from ntdll, which every process
 * has loaded (looked up at run time, so the binary imports nothing more). */
struct object_basic_information {
	ULONG attributes;
	ACCESS_MASK granted_access;
	ULONG handle_count, pointer_count;
	ULONG reserved[10];
};
typedef LONG (WINAPI *nt_query_object_fn)(HANDLE, int, void *, ULONG, ULONG *);

/* Whether a handle was opened with write access. When Windows does not
 * say, it counts as writable: a write then fails as on a locked card. */
static int handle_grants_write(HANDLE h)
{
	HMODULE nt = GetModuleHandleW(L"ntdll.dll");
	nt_query_object_fn query = NULL;
	struct object_basic_information info;
	ULONG got = 0;

	if (nt)
		query = (nt_query_object_fn) (void (*)(void))
			GetProcAddress(nt, "NtQueryObject");
	if (!query || query(h, 0, &info, sizeof(info), &got) < 0)
		return 1;
	return (info.granted_access & (FILE_WRITE_DATA | GENERIC_WRITE)) != 0;
}

/* --device: the path, opened read/write, or read-only when that is refused. */
static int open_path(int *is_disk)
{
	wchar_t *path = widen(gc_opt.device);

	if (!path)
		return gc_fail("invalid", "the device path is not UTF-8");
	d.h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE,
			  FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
			  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	d.writable = 1;
	if (d.h == INVALID_HANDLE_VALUE &&
	    (GetLastError() == ERROR_ACCESS_DENIED ||
	     GetLastError() == ERROR_WRITE_PROTECT)) {
		d.h = CreateFileW(path, GENERIC_READ,
				  FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
				  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
		d.writable = 0;
	}
	free(path);
	if (d.h == INVALID_HANDLE_VALUE)
		return win_error_fail(GetLastError(), gc_opt.device);
	*is_disk = GetFileType(d.h) == FILE_TYPE_DISK &&
		   !strncmp(gc_opt.device, "\\\\.\\", 4);
	return 0;
}

/*
 * --handle: a handle the parent opened, checked and let this process
 * inherit, so the disk is the one it checked and no path is opened again.
 * A disk is what answers IOCTL_DISK_GET_DRIVE_GEOMETRY_EX; anything else
 * of FILE_TYPE_DISK is a file.
 */
static int open_handle(int *is_disk)
{
	DISK_GEOMETRY_EX geo;
	DWORD flags, got;

	d.h = (HANDLE) (intptr_t) gc_opt.handle;
	if (!GetHandleInformation(d.h, &flags) ||
	    GetFileType(d.h) != FILE_TYPE_DISK) {
		d.h = INVALID_HANDLE_VALUE;
		return gc_fail("invalid", "--handle %lld is not an open file or disk",
			       gc_opt.handle);
	}
	d.writable = handle_grants_write(d.h);
	*is_disk = DeviceIoControl(d.h, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, NULL,
				   0, &geo, sizeof(geo), &got, NULL) != 0;
	return 0;
}

int disk_open(void)
{
	LARGE_INTEGER size;
	DWORD got;
	int is_disk = 0;

	if (d.is_open)
		return 0;
	if (gc_opt.fd >= 0)
		return gc_fail("unsupported", "--fd is not supported on Windows");
	if (gc_opt.handle >= 0) {
		if (open_handle(&is_disk))
			return -1;
	} else {
		if (!gc_opt.device)
			return gc_fail("invalid", "no --device or --handle given");
		if (open_path(&is_disk))
			return -1;
	}
	/* Signalled at the end of each transfer, which also covers a handle
	 * opened for overlapped I/O. */
	d.event = CreateEventW(NULL, TRUE, FALSE, NULL);
	if (!d.event)
		return win_error_fail(GetLastError(), "CreateEvent");
	d.align = 1;
	if (is_disk) {
		DISK_GEOMETRY_EX geo;
		GET_LENGTH_INFORMATION len;

		if (DeviceIoControl(d.h, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, NULL,
				    0, &geo, sizeof(geo), &got, NULL)) {
			d.align = geo.Geometry.BytesPerSector;
			d.size = geo.DiskSize.QuadPart;
		}
		if (DeviceIoControl(d.h, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0,
				    &len, sizeof(len), &got, NULL))
			d.size = len.Length.QuadPart;
		if (d.align < 512 || (d.align & (d.align - 1)))
			d.align = 512;
		if (d.writable &&
		    !DeviceIoControl(d.h, IOCTL_DISK_IS_WRITABLE, NULL, 0,
				     NULL, 0, &got, NULL) &&
		    GetLastError() == ERROR_WRITE_PROTECT)
			d.writable = 0;
	} else {
		if (!GetFileSizeEx(d.h, &size))
			return win_error_fail(GetLastError(), gc_opt.device ?
					      gc_opt.device : "--handle");
		d.size = size.QuadPart;
	}
	d.bounce = alloc_bounce();
	if (!d.bounce)
		return gc_fail("io", "out of memory");
	d.is_open = 1;
	return 0;
}

static errcode_t raw_io(int write, long long pos, void *buf, size_t len)
{
	while (len) {
		OVERLAPPED ov;
		DWORD n = len > (1u << 30) ? (1u << 30) : (DWORD) len, done = 0;
		BOOL ok;

		memset(&ov, 0, sizeof(ov));
		ov.Offset = (DWORD) pos;
		ov.OffsetHigh = (DWORD) ((unsigned long long) pos >> 32);
		ov.hEvent = d.event;
		ResetEvent(d.event);
		ok = write ? WriteFile(d.h, buf, n, &done, &ov)
			   : ReadFile(d.h, buf, n, &done, &ov);
		if (!ok && GetLastError() == ERROR_IO_PENDING)
			ok = GetOverlappedResult(d.h, &ov, &done, TRUE);
		if (!ok) {
			DWORD e = GetLastError();

			if (e == ERROR_WRITE_PROTECT || e == ERROR_ACCESS_DENIED)
				return EACCES;
			if (e == ERROR_HANDLE_EOF)
				return write ? EXT2_ET_SHORT_WRITE : EXT2_ET_SHORT_READ;
			return EIO;
		}
		if (done == 0)
			return write ? EXT2_ET_SHORT_WRITE : EXT2_ET_SHORT_READ;
		pos += done;
		buf = (char *) buf + done;
		len -= done;
	}
	return 0;
}

errcode_t disk_sync(void)
{
	if (!d.is_open || !d.writable)
		return 0;
	return FlushFileBuffers(d.h) ? 0 : EIO;
}

void disk_close(void)
{
	if (!d.is_open)
		return;
	CloseHandle(d.h);
	CloseHandle(d.event);
	VirtualFree(d.bounce, 0, MEM_RELEASE);
	d.is_open = 0;
}

#else /* POSIX */

int disk_open(void)
{
	struct stat st;
	int flags;

	if (d.is_open)
		return 0;
	if (gc_opt.handle >= 0)
		return gc_fail("unsupported", "--handle is only supported on Windows");
	if (gc_opt.fd >= 0) {
		d.fd = gc_opt.fd;
		d.own_fd = 0;
		flags = fcntl(d.fd, F_GETFL);
		if (flags < 0)
			return gc_fail("io", "descriptor %d: %s", d.fd,
				       strerror(errno));
		d.writable = (flags & O_ACCMODE) == O_RDWR;
	} else {
		if (!gc_opt.device)
			return gc_fail("invalid", "no --device or --fd given");
		d.fd = open(gc_opt.device, O_RDWR | O_CLOEXEC);
		d.writable = 1;
		if (d.fd < 0 && (errno == EACCES || errno == EROFS ||
				 errno == EPERM)) {
			d.fd = open(gc_opt.device, O_RDONLY | O_CLOEXEC);
			d.writable = 0;
		}
		if (d.fd < 0)
			return gc_fail(errno == ENOENT ? "not_found" :
				       errno == EACCES || errno == EPERM ?
				       "forbidden" : "io", "%s: %s",
				       gc_opt.device, strerror(errno));
		d.own_fd = 1;
	}
	if (fstat(d.fd, &st) < 0)
		return gc_fail("io", "stat: %s", strerror(errno));
	d.align = 1;
	if (S_ISREG(st.st_mode)) {
		d.size = st.st_size;
	} else if (S_ISBLK(st.st_mode) || S_ISCHR(st.st_mode)) {
#if defined(__APPLE__)
		uint32_t bs = 0, w = 1;
		uint64_t count = 0;

		if (ioctl(d.fd, DKIOCGETBLOCKSIZE, &bs) == 0 &&
		    ioctl(d.fd, DKIOCGETBLOCKCOUNT, &count) == 0) {
			d.align = bs;
			d.size = (long long) (count * bs);
		}
		if (d.writable && ioctl(d.fd, DKIOCISWRITABLE, &w) == 0 && !w)
			d.writable = 0;
#elif defined(__linux__)
		int ss = 0, ro = 0;
		unsigned long long bytes = 0;

		if (ioctl(d.fd, BLKSSZGET, &ss) == 0)
			d.align = ss;
		if (ioctl(d.fd, BLKGETSIZE64, &bytes) == 0)
			d.size = (long long) bytes;
		if (d.writable && ioctl(d.fd, BLKROGET, &ro) == 0 && ro)
			d.writable = 0;
#endif
		if (!d.size)
			d.size = lseek(d.fd, 0, SEEK_END);
		if (d.align < 512 || (d.align & (d.align - 1)))
			d.align = 512;
#ifdef F_NOCACHE
		(void) fcntl(d.fd, F_NOCACHE, 1);
#endif
	} else {
		return gc_fail("invalid", "not a file or a disk");
	}
	d.bounce = alloc_bounce();
	if (!d.bounce)
		return gc_fail("io", "out of memory");
	d.is_open = 1;
	return 0;
}

static errcode_t raw_io(int write, long long pos, void *buf, size_t len)
{
	while (len) {
		ssize_t n = write ? pwrite(d.fd, buf, len, pos)
				  : pread(d.fd, buf, len, pos);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return errno;
		}
		if (n == 0)
			return write ? EXT2_ET_SHORT_WRITE : EXT2_ET_SHORT_READ;
		pos += n;
		buf = (char *) buf + n;
		len -= n;
	}
	return 0;
}

errcode_t disk_sync(void)
{
	if (!d.is_open || !d.writable)
		return 0;
#ifdef F_FULLFSYNC
	if (fcntl(d.fd, F_FULLFSYNC) == 0)
		return 0;
#endif
	if (fsync(d.fd) < 0 && errno != EINVAL && errno != ENOTSUP)
		return errno;
	return 0;
}

void disk_close(void)
{
	if (!d.is_open)
		return;
	if (d.own_fd)
		close(d.fd);
	free(d.bounce);
	d.is_open = 0;
}

#endif

/*
 * Test hook: with GIZLET_CARD_TEST_CRASH_AFTER=N in the environment the
 * process exits with status 99 instead of making its (N+1)th write, as if
 * the card had been pulled. tests/test_card.py uses it to check that a
 * write cut short at any point is one e2fsck -p repairs.
 */
static void test_crash_point(void)
{
	static long long left = -2;

	if (left == -2) {
		const char *e = getenv("GIZLET_CARD_TEST_CRASH_AFTER");

		left = e && *e ? atoll(e) : -1;
	}
	if (left == 0) {
		fflush(stdout);
		_exit(99);
	}
	if (left > 0)
		left--;
}

/*
 * Test hook: with GIZLET_CARD_TEST_DROP_WRITES_FROM=N in the environment
 * (on image files only, never raw devices) writes reaching past byte N
 * succeed without touching the file, simulating a fake-capacity card.
 */
static int test_drop_write(long long pos, size_t len)
{
	static long long from = -2;

	if (d.align > 1)
		return 0;
	if (from == -2) {
		const char *e = getenv("GIZLET_CARD_TEST_DROP_WRITES_FROM");

		from = e && *e ? atoll(e) : -1;
	}
	return from >= 0 && pos + (long long) len > from;
}

errcode_t disk_read(long long pos, void *buf, size_t len)
{
	unsigned char *out = buf;
	errcode_t err;

	if (d.align <= 1) {
		err = raw_io(0, pos, buf, len);
		if (!err)
			d.bytes_read += len;
		return err;
	}
	while (len) {
		long long start = pos - pos % d.align;
		size_t lead = (size_t) (pos - start);
		size_t chunk = len < BOUNCE_SIZE - lead ? len : BOUNCE_SIZE - lead;
		size_t span = (lead + chunk + d.align - 1) / d.align * d.align;

		err = raw_io(0, start, d.bounce, span);
		if (err)
			return err;
		memcpy(out, d.bounce + lead, chunk);
		d.bytes_read += chunk;
		out += chunk;
		pos += chunk;
		len -= chunk;
	}
	return 0;
}

errcode_t disk_write(long long pos, const void *buf, size_t len)
{
	const unsigned char *in = buf;
	errcode_t err;

	if (!d.writable)
		return EROFS;
	if (d.limit && (pos < d.base || pos + (long long) len > d.base + d.limit))
		return EXT2_ET_BAD_BLOCK_NUM;
	test_crash_point();
	if (d.align <= 1) {
		if (test_drop_write(pos, len)) {
			d.bytes_written += len;
			return 0;
		}
		err = raw_io(1, pos, (void *) buf, len);
		if (!err)
			d.bytes_written += len;
		return err;
	}
	while (len) {
		long long start = pos - pos % d.align;
		size_t lead = (size_t) (pos - start);
		size_t chunk = len < BOUNCE_SIZE - lead ? len : BOUNCE_SIZE - lead;
		size_t span = (lead + chunk + d.align - 1) / d.align * d.align;

		if (lead || span != lead + chunk) {
			/* A partial sector: read it first. */
			err = raw_io(0, start, d.bounce, span);
			if (err)
				return err;
		}
		memcpy(d.bounce + lead, in, chunk);
		err = raw_io(1, start, d.bounce, span);
		if (err)
			return err;
		d.bytes_written += chunk;
		in += chunk;
		pos += chunk;
		len -= chunk;
	}
	return 0;
}

/* ---- io_manager ---- */

/*
 * A direct-mapped cache of single blocks of at most 4 KiB, keyed by byte
 * position so that libext2fs switching between 1 KiB (superblock) and
 * 4 KiB transfers needs no flush. Write-through: the card always has
 * the latest data, so multi-block reads go straight to it.
 */
#define CACHE_SLOTS 4096
#define CACHE_MAX 4096

struct cache_slot {
	long long pos;
	int size;			/* 0: empty */
	unsigned char *data;
};

struct channel_data {
	struct cache_slot slots[CACHE_SLOTS];
	struct struct_io_stats stats;
};

static struct cache_slot *cache_slot(struct channel_data *cd, long long pos)
{
	return &cd->slots[(unsigned long long) (pos >> 12) % CACHE_SLOTS];
}

static void cache_drop(struct channel_data *cd)
{
	int i;

	for (i = 0; i < CACHE_SLOTS; i++) {
		free(cd->slots[i].data);
		cd->slots[i].data = NULL;
		cd->slots[i].size = 0;
	}
}

static void cache_put(struct channel_data *cd, long long pos, int size,
		      const void *data)
{
	struct cache_slot *s = cache_slot(cd, pos);

	if (size > CACHE_MAX)
		return;
	if (!s->data) {
		s->data = malloc(CACHE_MAX);
		if (!s->data)
			return;
	}
	memcpy(s->data, data, size);
	s->pos = pos;
	s->size = size;
}

static void cache_forget(struct channel_data *cd, long long pos, size_t len)
{
	long long page, first = pos >> 12, last = (pos + (long long) len - 1) >> 12;

	if (!len)
		return;
	if (last - first >= CACHE_SLOTS) {
		int i;

		for (i = 0; i < CACHE_SLOTS; i++) {
			struct cache_slot *s = &cd->slots[i];

			if (s->size && s->pos < pos + (long long) len &&
			    s->pos + s->size > pos)
				s->size = 0;
		}
		return;
	}
	for (page = first; page <= last; page++) {
		struct cache_slot *s = cache_slot(cd, page << 12);

		if (s->size && s->pos < pos + (long long) len &&
		    s->pos + s->size > pos)
			s->size = 0;
	}
}

static errcode_t gc_open(const char *name, int flags, io_channel *channel)
{
	io_channel io;
	struct channel_data *cd;

	if (!d.is_open)
		return EXT2_ET_BAD_DEVICE_NAME;
	if ((flags & IO_FLAG_RW) && !d.writable)
		return EROFS;
	io = calloc(1, sizeof(*io));
	cd = calloc(1, sizeof(*cd));
	if (!io || !cd) {
		free(io);
		free(cd);
		return EXT2_ET_NO_MEMORY;
	}
	io->magic = EXT2_ET_MAGIC_IO_CHANNEL;
	io->manager = gc_io_manager;
	io->name = malloc(strlen(name) + 1);
	if (!io->name) {
		free(io);
		free(cd);
		return EXT2_ET_NO_MEMORY;
	}
	strcpy(io->name, name);
	io->block_size = 1024;
	io->refcount = 1;
	io->flags = CHANNEL_FLAGS_WRITETHROUGH;
	io->private_data = cd;
	cd->stats.num_fields = 4;
	*channel = io;
	return 0;
}

static errcode_t gc_close(io_channel ch)
{
	struct channel_data *cd = ch->private_data;

	if (--ch->refcount > 0)
		return 0;
	cache_drop(cd);
	free(cd);
	free(ch->name);
	free(ch);
	return 0;
}

static errcode_t gc_set_blksize(io_channel ch, int blksize)
{
	ch->block_size = blksize;
	return 0;
}

static errcode_t gc_read_blk64(io_channel ch, unsigned long long block,
			       int count, void *data)
{
	struct channel_data *cd = ch->private_data;
	size_t size = count < 0 ? (size_t) -count : (size_t) count * ch->block_size;
	long long pos = d.base + (long long) block * ch->block_size;
	errcode_t err;

	if (count == 1) {
		struct cache_slot *s = cache_slot(cd, pos);

		if (s->size == (int) size && s->pos == pos) {
			memcpy(data, s->data, size);
			cd->stats.cache_hits++;
			return 0;
		}
		cd->stats.cache_misses++;
	}
	err = disk_read(pos, data, size);
	if (err)
		return err;
	cd->stats.bytes_read += size;
	if (count == 1)
		cache_put(cd, pos, (int) size, data);
	return 0;
}

static errcode_t gc_write_blk64(io_channel ch, unsigned long long block,
				int count, const void *data)
{
	struct channel_data *cd = ch->private_data;
	size_t size = count < 0 ? (size_t) -count : (size_t) count * ch->block_size;
	long long pos = d.base + (long long) block * ch->block_size;
	errcode_t err;

	err = disk_write(pos, data, size);
	if (err)
		return err;
	cd->stats.bytes_written += size;
	cache_forget(cd, pos, size);
	if (count == 1)
		cache_put(cd, pos, (int) size, data);
	return 0;
}

static errcode_t gc_read_blk(io_channel ch, unsigned long block, int count,
			     void *data)
{
	return gc_read_blk64(ch, block, count, data);
}

static errcode_t gc_write_blk(io_channel ch, unsigned long block, int count,
			      const void *data)
{
	return gc_write_blk64(ch, block, count, data);
}

static errcode_t gc_flush(io_channel ch)
{
	(void) ch;
	return disk_sync();
}

static errcode_t gc_set_option(io_channel ch, const char *option,
			       const char *arg)
{
	(void) ch;
	(void) option;
	(void) arg;
	return EXT2_ET_INVALID_ARGUMENT;
}

static errcode_t gc_get_stats(io_channel ch, io_stats *stats)
{
	struct channel_data *cd = ch->private_data;

	if (stats)
		*stats = &cd->stats;
	return 0;
}

static struct struct_io_manager gc_manager = {
	.magic = EXT2_ET_MAGIC_IO_MANAGER,
	.name = "gizlet-card I/O manager",
	.open = gc_open,
	.close = gc_close,
	.set_blksize = gc_set_blksize,
	.read_blk = gc_read_blk,
	.write_blk = gc_write_blk,
	.flush = gc_flush,
	.set_option = gc_set_option,
	.get_stats = gc_get_stats,
	.read_blk64 = gc_read_blk64,
	.write_blk64 = gc_write_blk64,
};

io_manager gc_io_manager = &gc_manager;
