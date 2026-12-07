/*
 * gizlet-card: the computer's own filesystem. Paths are UTF-8; symbolic
 * links are reported as links and never followed.
 *
 * Copyright (C) 2026 Gizlet contributors. GPL-2.0; see LICENSE.
 */
#include "gc.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

static int cmp_host_entry(const void *a, const void *b)
{
	return strcmp(((const struct host_entry *) a)->name,
		      ((const struct host_entry *) b)->name);
}

void host_free_list(struct host_entry *entries, size_t count)
{
	size_t i;

	for (i = 0; i < count; i++)
		free(entries[i].name);
	free(entries);
}

static void add_entry(struct host_entry **e, size_t *n, size_t *cap,
		      char *name, const struct host_stat *st, int bad)
{
	if (*n == *cap) {
		*cap = *cap ? *cap * 2 : 32;
		*e = realloc(*e, *cap * sizeof(**e));
		if (!*e) {
			fputs("gizlet-card: out of memory\n", stderr);
			exit(1);
		}
	}
	(*e)[*n].name = name;
	(*e)[*n].st = *st;
	(*e)[*n].bad_name = bad;
	(*n)++;
}

const char *host_basename(const char *path)
{
	const char *p = path + strlen(path), *end;

	while (p > path && (p[-1] == '/'
#ifdef _WIN32
			    || p[-1] == '\\'
#endif
			    ))
		p--;
	end = p;
	while (p > path && p[-1] != '/'
#ifdef _WIN32
	       && p[-1] != '\\' && p[-1] != ':'
#endif
	       )
		p--;
	(void) end;
	return p;
}

#ifdef _WIN32

static DWORD last_error;

static wchar_t *to_wide(const char *s)
{
	int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, NULL, 0);
	wchar_t *w;

	if (n <= 0)
		return NULL;
	w = gc_xmalloc(n * sizeof(wchar_t));
	MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, w, n);
	return w;
}

/* An absolute \\?\ path, so that paths longer than MAX_PATH work. */
static wchar_t *long_path(const char *path)
{
	wchar_t *w = to_wide(path), *full, *out;
	DWORD n;

	if (!w) {
		last_error = ERROR_INVALID_NAME;
		return NULL;
	}
	if (!wcsncmp(w, L"\\\\?\\", 4))
		return w;
	n = GetFullPathNameW(w, 0, NULL, NULL);
	if (!n) {
		last_error = GetLastError();
		free(w);
		return NULL;
	}
	full = gc_xmalloc((n + 1) * sizeof(wchar_t));
	GetFullPathNameW(w, n + 1, full, NULL);
	free(w);
	out = gc_xmalloc((wcslen(full) + 8) * sizeof(wchar_t));
	if (!wcsncmp(full, L"\\\\", 2)) {
		wcscpy(out, L"\\\\?\\UNC\\");
		wcscat(out, full + 2);
	} else {
		wcscpy(out, L"\\\\?\\");
		wcscat(out, full);
	}
	free(full);
	return out;
}

static char *from_wide(const wchar_t *w, int *bad)
{
	int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w, -1, NULL, 0, NULL, NULL);
	char *s;

	*bad = 0;
	if (n <= 0) {
		*bad = 1;
		n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
		s = gc_xmalloc(n > 0 ? n : 1);
		if (n > 0)
			WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL);
		else
			s[0] = 0;
		return s;
	}
	s = gc_xmalloc(n);
	WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w, -1, s, n, NULL, NULL);
	return s;
}

static long long unix_time(FILETIME ft)
{
	unsigned long long t = (unsigned long long) ft.dwHighDateTime << 32 | ft.dwLowDateTime;

	return (long long) (t / 10000000ULL) - 11644473600LL;
}

static FILETIME file_time(long long t)
{
	unsigned long long v = (unsigned long long) (t + 11644473600LL) * 10000000ULL;
	FILETIME ft;

	ft.dwLowDateTime = (DWORD) v;
	ft.dwHighDateTime = (DWORD) (v >> 32);
	return ft;
}

static enum host_type classify(DWORD attrs, DWORD tag)
{
	if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
		if (tag == IO_REPARSE_TAG_SYMLINK || tag == IO_REPARSE_TAG_MOUNT_POINT)
			return HOST_LINK;
	}
	if (attrs & FILE_ATTRIBUTE_DEVICE)
		return HOST_OTHER;
	return (attrs & FILE_ATTRIBUTE_DIRECTORY) ? HOST_DIR : HOST_FILE;
}

int host_lstat(const char *path, struct host_stat *st)
{
	wchar_t *w = long_path(path);
	WIN32_FILE_ATTRIBUTE_DATA a;
	DWORD tag = 0;

	memset(st, 0, sizeof(*st));
	if (!w)
		return -1;
	if (!GetFileAttributesExW(w, GetFileExInfoStandard, &a)) {
		last_error = GetLastError();
		free(w);
		st->type = HOST_NONE;
		return -1;
	}
	if (a.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
		WIN32_FIND_DATAW fd;
		HANDLE h = FindFirstFileW(w, &fd);

		if (h != INVALID_HANDLE_VALUE) {
			tag = fd.dwReserved0;
			FindClose(h);
		}
	}
	free(w);
	st->type = classify(a.dwFileAttributes, tag);
	st->size = (unsigned long long) a.nFileSizeHigh << 32 | a.nFileSizeLow;
	st->mtime = unix_time(a.ftLastWriteTime);
	return 0;
}

int host_exists(const char *path)
{
	wchar_t *w = long_path(path);
	DWORD a;

	if (!w)
		return 0;
	a = GetFileAttributesW(w);
	free(w);
	return a != INVALID_FILE_ATTRIBUTES;
}

int host_list(const char *path, struct host_entry **entries, size_t *count)
{
	struct host_entry *e = NULL;
	size_t n = 0, cap = 0;
	wchar_t *w = long_path(path), *pattern;
	WIN32_FIND_DATAW fd;
	HANDLE h;

	if (!w)
		return host_fail("listing", path);
	pattern = gc_xmalloc((wcslen(w) + 3) * sizeof(wchar_t));
	wcscpy(pattern, w);
	wcscat(pattern, L"\\*");
	free(w);
	h = FindFirstFileExW(pattern, FindExInfoBasic, &fd, FindExSearchNameMatch,
			     NULL, FIND_FIRST_EX_LARGE_FETCH);
	free(pattern);
	if (h == INVALID_HANDLE_VALUE) {
		last_error = GetLastError();
		if (last_error == ERROR_FILE_NOT_FOUND) {
			*entries = NULL;
			*count = 0;
			return 0;
		}
		return host_fail("listing", path);
	}
	do {
		struct host_stat st;
		int bad;
		char *name;

		if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L".."))
			continue;
		name = from_wide(fd.cFileName, &bad);
		st.type = classify(fd.dwFileAttributes, fd.dwReserved0);
		st.size = (unsigned long long) fd.nFileSizeHigh << 32 | fd.nFileSizeLow;
		st.mtime = unix_time(fd.ftLastWriteTime);
		add_entry(&e, &n, &cap, name, &st, bad);
	} while (FindNextFileW(h, &fd));
	last_error = GetLastError();
	FindClose(h);
	if (last_error != ERROR_NO_MORE_FILES) {
		host_free_list(e, n);
		return host_fail("listing", path);
	}
	if (n)
		qsort(e, n, sizeof(*e), cmp_host_entry);
	*entries = e;
	*count = n;
	return 0;
}

struct host_file {
	HANDLE h;
};

static struct host_file *open_handle(const char *path, DWORD access, DWORD share,
				     DWORD disposition, DWORD flags)
{
	wchar_t *w = long_path(path);
	struct host_file *f;
	HANDLE h;

	if (!w)
		return NULL;
	h = CreateFileW(w, access, share, NULL, disposition, flags, NULL);
	free(w);
	if (h == INVALID_HANDLE_VALUE) {
		last_error = GetLastError();
		return NULL;
	}
	f = gc_xmalloc(sizeof(*f));
	f->h = h;
	return f;
}

struct host_file *host_open_read(const char *path)
{
	return open_handle(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
			   OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN);
}

struct host_file *host_create(const char *path)
{
	return open_handle(path, GENERIC_WRITE, 0, CREATE_NEW,
			   FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN);
}

long long host_read(struct host_file *f, void *buf, size_t len)
{
	DWORD n = 0;

	if (len > (1u << 30))
		len = 1u << 30;
	if (!ReadFile(f->h, buf, (DWORD) len, &n, NULL)) {
		last_error = GetLastError();
		if (last_error == ERROR_HANDLE_EOF)
			return 0;
		gc_fail("io", "reading a file on the computer: Windows error %lu",
			(unsigned long) last_error);
		return -1;
	}
	return n;
}

int host_pread(void *priv, unsigned long long off, void *buf, size_t len, size_t *got)
{
	struct host_file *f = priv;
	size_t done = 0;

	while (done < len) {
		DWORD n = 0, want = len - done > (1u << 30) ? (1u << 30) : (DWORD) (len - done);
		unsigned long long at = off + done;
		OVERLAPPED ov;

		memset(&ov, 0, sizeof(ov));
		ov.Offset = (DWORD) at;
		ov.OffsetHigh = (DWORD) (at >> 32);
		if (!ReadFile(f->h, (char *) buf + done, want, &n, &ov)) {
			last_error = GetLastError();
			if (last_error == ERROR_HANDLE_EOF)
				break;
			return gc_fail("io", "reading a file on the computer: Windows error %lu",
				       (unsigned long) last_error);
		}
		if (!n)
			break;
		done += n;
	}
	*got = done;
	return 0;
}

int host_write(struct host_file *f, const void *buf, size_t len)
{
	while (len) {
		DWORD n = 0, want = len > (1u << 30) ? (1u << 30) : (DWORD) len;

		if (!WriteFile(f->h, buf, want, &n, NULL)) {
			last_error = GetLastError();
			return host_fail("writing", "a file on the computer");
		}
		buf = (const char *) buf + n;
		len -= n;
	}
	return 0;
}

int host_close(struct host_file *f)
{
	BOOL ok = CloseHandle(f->h);

	free(f);
	if (!ok) {
		last_error = GetLastError();
		return -1;
	}
	return 0;
}

int host_mkdir(const char *path)
{
	wchar_t *w = long_path(path);
	BOOL ok;

	if (!w)
		return -1;
	ok = CreateDirectoryW(w, NULL);
	if (!ok)
		last_error = GetLastError();
	free(w);
	return ok ? 0 : -1;
}

int host_set_mtime(const char *path, long long mtime, int is_dir)
{
	struct host_file *f = open_handle(path, FILE_WRITE_ATTRIBUTES,
					  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
					  OPEN_EXISTING,
					  is_dir ? FILE_FLAG_BACKUP_SEMANTICS : 0);
	FILETIME ft = file_time(mtime);
	BOOL ok;

	if (!f)
		return -1;
	ok = SetFileTime(f->h, NULL, &ft, &ft);
	host_close(f);
	return ok ? 0 : -1;
}

int host_remove_file(const char *path)
{
	wchar_t *w = long_path(path);
	BOOL ok;

	if (!w)
		return -1;
	ok = DeleteFileW(w);
	free(w);
	return ok ? 0 : -1;
}

char *host_join(const char *dir, const char *name)
{
	size_t a = strlen(dir), b = strlen(name);
	char *p = gc_xmalloc(a + b + 2);
	int sep = a && dir[a - 1] != '\\' && dir[a - 1] != '/';

	memcpy(p, dir, a);
	if (sep)
		p[a++] = '\\';
	memcpy(p + a, name, b + 1);
	return p;
}

int host_fail(const char *what, const char *path)
{
	const char *code = "io";

	switch (last_error) {
	case ERROR_FILE_NOT_FOUND:
	case ERROR_PATH_NOT_FOUND:
		code = "not_found";
		break;
	case ERROR_FILE_EXISTS:
	case ERROR_ALREADY_EXISTS:
		code = "exists";
		break;
	case ERROR_ACCESS_DENIED:
	case ERROR_SHARING_VIOLATION:
	case ERROR_WRITE_PROTECT:
		code = "forbidden";
		break;
	case ERROR_DISK_FULL:
	case ERROR_HANDLE_DISK_FULL:
		code = "no_space";
		break;
	case ERROR_INVALID_NAME:
	case ERROR_FILENAME_EXCED_RANGE:
		code = "invalid";
		break;
	default:
		break;
	}
	return gc_fail(code, "%s %s: Windows error %lu", what, path,
		       (unsigned long) last_error);
}

#else /* POSIX */

static int last_errno;

static enum host_type mode_type(mode_t m)
{
	if (S_ISREG(m))
		return HOST_FILE;
	if (S_ISDIR(m))
		return HOST_DIR;
	if (S_ISLNK(m))
		return HOST_LINK;
	return HOST_OTHER;
}

static void fill_stat(const struct stat *s, struct host_stat *st)
{
	st->type = mode_type(s->st_mode);
	st->size = (unsigned long long) s->st_size;
	st->mtime = (long long) s->st_mtime;
}

int host_lstat(const char *path, struct host_stat *st)
{
	struct stat s;

	memset(st, 0, sizeof(*st));
	if (lstat(path, &s) < 0) {
		last_errno = errno;
		st->type = HOST_NONE;
		return -1;
	}
	fill_stat(&s, st);
	return 0;
}

int host_exists(const char *path)
{
	struct stat s;

	return lstat(path, &s) == 0;
}

int host_list(const char *path, struct host_entry **entries, size_t *count)
{
	struct host_entry *e = NULL;
	size_t n = 0, cap = 0;
	struct dirent *de;
	DIR *d;
	int fd;

	fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0 || !(d = fdopendir(fd))) {
		last_errno = errno;
		if (fd >= 0)
			close(fd);
		return host_fail("listing", path);
	}
	while ((errno = 0, de = readdir(d))) {
		struct stat s;
		struct host_stat st;

		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
			continue;
		if (fstatat(fd, de->d_name, &s, AT_SYMLINK_NOFOLLOW) < 0) {
			last_errno = errno;
			if (errno == ENOENT)
				continue;
			closedir(d);
			host_free_list(e, n);
			return host_fail("reading", de->d_name);
		}
		fill_stat(&s, &st);
		add_entry(&e, &n, &cap, gc_strdup(de->d_name), &st,
			  !gc_utf8_valid(de->d_name, strlen(de->d_name)));
	}
	last_errno = errno;
	closedir(d);
	if (last_errno) {
		host_free_list(e, n);
		return host_fail("listing", path);
	}
	if (n)
		qsort(e, n, sizeof(*e), cmp_host_entry);
	*entries = e;
	*count = n;
	return 0;
}

struct host_file {
	int fd;
};

struct host_file *host_open_read(const char *path)
{
	int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	struct host_file *f;

	if (fd < 0) {
		last_errno = errno;
		return NULL;
	}
	f = gc_xmalloc(sizeof(*f));
	f->fd = fd;
	return f;
}

struct host_file *host_create(const char *path)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666);
	struct host_file *f;

	if (fd < 0) {
		last_errno = errno;
		return NULL;
	}
	f = gc_xmalloc(sizeof(*f));
	f->fd = fd;
	return f;
}

long long host_read(struct host_file *f, void *buf, size_t len)
{
	for (;;) {
		ssize_t n = read(f->fd, buf, len);

		if (n >= 0)
			return n;
		if (errno == EINTR)
			continue;
		last_errno = errno;
		gc_fail("io", "reading a file on the computer: %s", strerror(errno));
		return -1;
	}
}

int host_pread(void *priv, unsigned long long off, void *buf, size_t len, size_t *got)
{
	struct host_file *f = priv;
	size_t done = 0;

	while (done < len) {
		ssize_t n = pread(f->fd, (char *) buf + done, len - done, (off_t) (off + done));

		if (n < 0) {
			if (errno == EINTR)
				continue;
			last_errno = errno;
			return gc_fail("io", "reading a file on the computer: %s", strerror(errno));
		}
		if (n == 0)
			break;
		done += (size_t) n;
	}
	*got = done;
	return 0;
}

int host_write(struct host_file *f, const void *buf, size_t len)
{
	while (len) {
		ssize_t n = write(f->fd, buf, len);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			last_errno = errno;
			return host_fail("writing", "a file on the computer");
		}
		buf = (const char *) buf + n;
		len -= (size_t) n;
	}
	return 0;
}

int host_close(struct host_file *f)
{
	int rc = close(f->fd);

	if (rc < 0)
		last_errno = errno;
	free(f);
	return rc;
}

int host_mkdir(const char *path)
{
	if (mkdir(path, 0777) < 0) {
		last_errno = errno;
		return -1;
	}
	return 0;
}

int host_set_mtime(const char *path, long long mtime, int is_dir)
{
	struct timespec ts[2];

	(void) is_dir;
	ts[0].tv_sec = (time_t) mtime;
	ts[0].tv_nsec = 0;
	ts[1] = ts[0];
	if (utimensat(AT_FDCWD, path, ts, AT_SYMLINK_NOFOLLOW) < 0) {
		last_errno = errno;
		return -1;
	}
	return 0;
}

int host_remove_file(const char *path)
{
	return unlink(path);
}

char *host_join(const char *dir, const char *name)
{
	size_t a = strlen(dir), b = strlen(name);
	char *p = gc_xmalloc(a + b + 2);

	memcpy(p, dir, a);
	if (a && dir[a - 1] != '/')
		p[a++] = '/';
	memcpy(p + a, name, b + 1);
	return p;
}

int host_fail(const char *what, const char *path)
{
	const char *code = "io";

	switch (last_errno) {
	case ENOENT:
	case ENOTDIR:
		code = "not_found";
		break;
	case EEXIST:
		code = "exists";
		break;
	case EACCES:
	case EPERM:
	case EROFS:
		code = "forbidden";
		break;
	case ENOSPC:
	case EDQUOT:
		code = "no_space";
		break;
	case ELOOP:
		code = "forbidden";
		break;
	case ENAMETOOLONG:
	case EILSEQ:
		code = "invalid";
		break;
	default:
		break;
	}
	return gc_fail(code, "%s %s: %s", what, path, strerror(last_errno));
}

#endif
