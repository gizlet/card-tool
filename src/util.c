/*
 * gizlet-card: errors, output, progress events and interruption.
 *
 * Copyright (C) 2026 Gizlet contributors. GPL-2.0; see LICENSE.
 */
#include "gc.h"

#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#endif

struct gc_error gc_err;
struct gc_options gc_opt = { NULL, -1, -1, 0, 0, 0, 0, 0, 0 };
volatile int gc_stop_requested;

void gc_clear_error(void)
{
	memset(&gc_err, 0, sizeof(gc_err));
}

static int set_error(const char *code, const char *fmt, va_list ap)
{
	/* The first error of a request is the one reported. */
	if (gc_err.code)
		return -1;
	gc_err.code = code;
	vsnprintf(gc_err.message, sizeof(gc_err.message), fmt, ap);
	return -1;
}

int gc_fail(const char *code, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	set_error(code, fmt, ap);
	va_end(ap);
	return -1;
}

int gc_fail_space(long long needed, long long free_bytes)
{
	if (gc_err.code)
		return -1;
	gc_fail("no_space", "%lld bytes are needed and %lld are free",
		needed, free_bytes);
	gc_err.has_space = 1;
	gc_err.needed = needed;
	gc_err.free = free_bytes;
	return -1;
}

int gc_fail_verify(long long offset, const char *fmt, ...)
{
	va_list ap;

	if (gc_err.code)
		return -1;
	va_start(ap, fmt);
	set_error("verify", fmt, ap);
	va_end(ap);
	gc_err.has_offset = 1;
	gc_err.offset = offset;
	return -1;
}

const char *gc_ext2_code(errcode_t err)
{
	switch (err) {
	case ENOSPC:
	case EXT2_ET_BLOCK_ALLOC_FAIL:
	case EXT2_ET_INODE_ALLOC_FAIL:
	case EXT2_ET_DIR_NO_SPACE:
	case EXT2_ET_TOOSMALL:
	case EXT2_ET_EA_NO_SPACE:
		return "no_space";
	case ENOENT:
	case EXT2_ET_FILE_NOT_FOUND:
		return "not_found";
	case EEXIST:
	case EXT2_ET_FILE_EXISTS:
	case EXT2_ET_DIR_EXISTS:
		return "exists";
	case EACCES:
	case EPERM:
	case EROFS:
	case EXT2_ET_RO_FILSYS:
		return "forbidden";
	case EXT2_ET_UNSUPP_FEATURE:
	case EXT2_ET_RO_UNSUPP_FEATURE:
	case EXT2_ET_OP_NOT_SUPPORTED:
	case EXT2_ET_UNIMPLEMENTED:
	case EXT2_ET_LOAD_EXT_JOURNAL:
	case EXT2_ET_JOURNAL_UNSUPP_VERSION:
		return "unsupported";
	case EXT2_ET_BAD_MAGIC:
	case EXT2_ET_REV_TOO_HIGH:
	case EXT2_ET_UNEXPECTED_BLOCK_SIZE:
		return "invalid";
	case EIO:
	case ENXIO:
	case ENODEV:
	case EXT2_ET_SHORT_READ:
	case EXT2_ET_SHORT_WRITE:
	case EXT2_ET_LLSEEK_FAILED:
		return "io";
	case ENOMEM:
	case EXT2_ET_NO_MEMORY:
		return "io";
	default:
		break;
	}
	if (err >= EXT2_ET_BASE && err < EXT2_ET_BASE + 256)
		return "fs_errors";
	return "io";
}

int gc_fail_ext2(errcode_t err, const char *fmt, ...)
{
	char what[512];
	va_list ap;
	int first = !gc_err.code;

	va_start(ap, fmt);
	vsnprintf(what, sizeof(what), fmt, ap);
	va_end(ap);
	gc_fail(gc_ext2_code(err), "%s: %s", what, error_message(err));
	if (first)
		gc_err.from_fs = 1;
	return -1;
}

void gc_emit(cJSON *line)
{
	char *text = cJSON_PrintUnformatted(line);

	if (!text) {
		fputs("{\"ok\":false,\"error\":{\"code\":\"io\",\"message\":\"out of memory\"}}\n", stdout);
	} else {
		fputs(text, stdout);
		fputc('\n', stdout);
		free(text);
	}
	fflush(stdout);
}

cJSON *gc_num(long long v)
{
	return cJSON_CreateNumber((double) v);
}

void *gc_xmalloc(size_t n)
{
	void *p = malloc(n ? n : 1);

	if (!p) {
		fputs("gizlet-card: out of memory\n", stderr);
		exit(1);
	}
	return p;
}

char *gc_strdup(const char *s)
{
	size_t n = strlen(s) + 1;
	char *p = gc_xmalloc(n);

	memcpy(p, s, n);
	return p;
}

int gc_utf8_valid(const char *s, size_t len)
{
	const unsigned char *p = (const unsigned char *) s, *end = p + len;

	while (p < end) {
		unsigned c = *p, n, i;
		unsigned long cp;

		if (c < 0x80) {
			if (c == 0)
				return 0;
			p++;
			continue;
		}
		if (c >= 0xC2 && c <= 0xDF) {
			n = 1; cp = c & 0x1F;
		} else if (c >= 0xE0 && c <= 0xEF) {
			n = 2; cp = c & 0x0F;
		} else if (c >= 0xF0 && c <= 0xF4) {
			n = 3; cp = c & 0x07;
		} else {
			return 0;
		}
		if ((size_t) (end - p) <= n)
			return 0;
		for (i = 1; i <= n; i++) {
			if ((p[i] & 0xC0) != 0x80)
				return 0;
			cp = (cp << 6) | (p[i] & 0x3F);
		}
		if ((n == 2 && cp < 0x800) || (n == 3 && cp < 0x10000) ||
		    cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
			return 0;
		p += n + 1;
	}
	return 1;
}

/* ^[a-z0-9][a-z0-9._-]{0,31}$ */
int gc_asset_name_ok(const char *s, size_t len)
{
	size_t i;

	if (!s || len < 1 || len > 32)
		return 0;
	for (i = 0; i < len; i++) {
		unsigned char c = (unsigned char) s[i];

		if (i == 0) {
			if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')))
				return 0;
		} else {
			if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
			      c == '.' || c == '_' || c == '-'))
				return 0;
			if (c == '.' && s[i - 1] == '.')
				return 0;
		}
	}
	return 1;
}

/* Empty string, or normalized relative POSIX subpath not under .gizlet/. */
int gc_asset_mount_ok(const char *s, size_t len)
{
	const char *slash;
	size_t first_len;

	if (!s)
		return 0;
	if (len == 0)
		return 1;
	if (len > 200)
		return 0;
	for (first_len = 0; first_len < len; first_len++) {
		unsigned char c = (unsigned char) s[first_len];

		if (c < 0x20 || c == 0x7f)
			return 0;
	}
	if (memchr(s, 0, len) || !rust_utf8_ok(s, len))
		return 0;
	if (zip_name_problem(s) != NULL)
		return 0;
	slash = strchr(s, '/');
	first_len = slash ? (size_t) (slash - s) : len;
	if (first_len == 7 &&
	    s[0] == '.' &&
	    (s[1] == 'g' || s[1] == 'G') &&
	    (s[2] == 'i' || s[2] == 'I') &&
	    (s[3] == 'z' || s[3] == 'Z') &&
	    (s[4] == 'l' || s[4] == 'L') &&
	    (s[5] == 'e' || s[5] == 'E') &&
	    (s[6] == 't' || s[6] == 'T'))
		return 0;
	return 1;
}

/* The time, in nanoseconds, never the same twice in a process: every file
 * gizlet-card writes gets its own modification time, as the launcher's
 * install stamps (manifest.json's mtime) assume. */
void gc_now(long long *sec, long *nsec)
{
	static long long last_s;
	static long last_ns;
	long long s;
	long ns;
#ifdef _WIN32
	FILETIME ft;
	unsigned long long t;

	GetSystemTimePreciseAsFileTime(&ft);
	t = (unsigned long long) ft.dwHighDateTime << 32 | ft.dwLowDateTime;
	s = (long long) (t / 10000000ULL) - 11644473600LL;
	ns = (long) (t % 10000000ULL) * 100;
#else
	struct timespec ts;

	clock_gettime(CLOCK_REALTIME, &ts);
	s = (long long) ts.tv_sec;
	ns = ts.tv_nsec;
#endif
	if (s < last_s || (s == last_s && ns <= last_ns)) {
		s = last_s;
		ns = last_ns + 1;
		if (ns >= 1000000000L) {
			s++;
			ns = 0;
		}
	}
	last_s = s;
	last_ns = ns;
	*sec = s;
	*nsec = ns;
}

/* ---- progress ---- */

static cJSON *progress_id;
static uint64_t progress_last_ms;

static uint64_t now_ms(void)
{
#ifdef _WIN32
	return GetTickCount64();
#else
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t) ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
}

void gc_progress_begin(const cJSON *id)
{
	gc_progress_end();
	if (id)
		progress_id = cJSON_Duplicate(id, 1);
	progress_last_ms = 0;
}

void gc_progress_end(void)
{
	if (progress_id)
		cJSON_Delete(progress_id);
	progress_id = NULL;
}

void gc_progress(uint64_t done, uint64_t total, const char *name)
{
	cJSON *line, *p;
	uint64_t t;

	if (!progress_id)
		return;
	t = now_ms();
	if (done < total && progress_last_ms && t - progress_last_ms < 250)
		return;
	progress_last_ms = t;
	line = cJSON_CreateObject();
	cJSON_AddItemToObject(line, "id", cJSON_Duplicate(progress_id, 1));
	p = cJSON_AddObjectToObject(line, "progress");
	cJSON_AddItemToObject(p, "done", gc_num((long long) done));
	cJSON_AddItemToObject(p, "total", gc_num((long long) total));
	cJSON_AddStringToObject(p, "name", name ? name : "");
	gc_emit(line);
	cJSON_Delete(line);
}

/* ---- interruption ---- */

#ifdef _WIN32
static BOOL WINAPI console_handler(DWORD type)
{
	switch (type) {
	case CTRL_C_EVENT:
	case CTRL_BREAK_EVENT:
	case CTRL_CLOSE_EVENT:
		gc_stop_requested = 1;
		return TRUE;
	default:
		return FALSE;
	}
}
#else
static void on_signal(int sig)
{
	(void) sig;
	gc_stop_requested = 1;
}
#endif

void gc_install_signal_handlers(void)
{
#ifdef _WIN32
	SetConsoleCtrlHandler(console_handler, TRUE);
#else
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);
#endif
}

int gc_check_stop(void)
{
	if (gc_stop_requested)
		return gc_fail("interrupted", "stopped");
	return 0;
}
