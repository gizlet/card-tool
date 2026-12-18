/*
 * gizlet-card: command line and the serve loop.
 *
 *   gizlet-card [--device PATH | --fd N | --handle N] [--offset BYTES] [--any-uuid] COMMAND [JSON]
 *
 * Copyright (C) 2026 Gizlet contributors. GPL-2.0; see LICENSE.
 */
#include "gc.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#endif

static const char usage[] =
	"usage: gizlet-card [--device PATH | --fd N | --handle N] [--offset BYTES] [--any-uuid] COMMAND [JSON]\n"
	"       gizlet-card [--device PATH | --fd N | --handle N] [--any-uuid] grow [--target-bytes BYTES] [--create-exfat-p4] [JSON]\n"
	"       gizlet-card --version\n"
	"\n"
	"Reads and writes the ext4 data partition of a Gizlet OS card.\n"
	"COMMAND is one of open, info, stage, install, uninstall, asset_add,\n"
	"asset_remove, check, ls, get, put, rm, close, grow (whole disk, one-shot\n"
	"only) or serve (JSON requests on stdin, one per line). See README.md for\n"
	"the protocol.\n";

static int dispatch(const char *op, const cJSON *args, cJSON **result, int serving)
{
	int ok, rc;

	if (!strcmp(op, "grow")) {
		if (serving)
			return gc_fail("unsupported", "grow is one-shot only");
		return op_grow(args, result);
	}
	if (card_open())
		return -1;
	if (!strcmp(op, "open")) {
		*result = card_open_result();
		return 0;
	}
	if (!strcmp(op, "info"))
		return op_info(args, result);
	if (!strcmp(op, "check"))
		return card_check(result, &ok);
	if (!strcmp(op, "ls"))
		return op_ls(args, result);
	if (!strcmp(op, "get"))
		return op_get(args, result);
	if (!strcmp(op, "close"))
		return card_close(result);
	if (!strcmp(op, "stage"))
		rc = op_stage(args, result);
	else if (!strcmp(op, "put"))
		rc = op_put(args, result);
	else if (!strcmp(op, "rm"))
		rc = op_rm(args, result);
	else if (!strcmp(op, "install"))
		rc = op_install(args, result);
	else if (!strcmp(op, "uninstall"))
		rc = op_uninstall(args, result);
	else if (!strcmp(op, "asset_add"))
		rc = op_asset_add(args, result);
	else if (!strcmp(op, "asset_remove"))
		rc = op_asset_remove(args, result);
	else
		return gc_fail("unsupported", "unknown operation %s", op);
	if (rc && card.cleared_valid && gc_err.code &&
	    (!strcmp(gc_err.code, "fs_errors") ||
	     (gc_err.from_fs && !strcmp(gc_err.code, "io")))) {
		card.write_failed = 1;
		card.state = "errors";
		card.writable = 0;
	}
	return rc;
}

static cJSON *response(const cJSON *id, int rc, cJSON *result)
{
	cJSON *r = cJSON_CreateObject();

	if (id)
		cJSON_AddItemToObject(r, "id", cJSON_Duplicate(id, 1));
	if (!rc) {
		cJSON_AddBoolToObject(r, "ok", 1);
		cJSON_AddItemToObject(r, "result", result ? result : cJSON_CreateObject());
	} else {
		cJSON *e;

		cJSON_Delete(result);
		cJSON_AddBoolToObject(r, "ok", 0);
		e = cJSON_AddObjectToObject(r, "error");
		cJSON_AddStringToObject(e, "code", gc_err.code ? gc_err.code : "io");
		cJSON_AddStringToObject(e, "message", gc_err.message);
		if (gc_err.has_space) {
			cJSON_AddItemToObject(e, "needed", gc_num(gc_err.needed));
			cJSON_AddItemToObject(e, "free", gc_num(gc_err.free));
		}
		if (gc_err.has_offset)
			cJSON_AddItemToObject(e, "offset", gc_num(gc_err.offset));
	}
	return r;
}

/* Restores the valid flag and closes, as `close` does, without output. */
static int quiet_close(void)
{
	if (!card.is_open)
		return 0;
	gc_clear_error();
	return card_close(NULL);
}

static char *read_line(FILE *in)
{
	size_t cap = 4096, len = 0;
	char *buf = gc_xmalloc(cap);
	int c;

	while ((c = getc(in)) != EOF) {
		if (c == '\n')
			break;
		if (len + 1 == cap) {
			cap *= 2;
			buf = realloc(buf, cap);
			if (!buf) {
				fputs("gizlet-card: out of memory\n", stderr);
				exit(1);
			}
		}
		buf[len++] = (char) c;
	}
	if (c == EOF && len == 0) {
		free(buf);
		return NULL;
	}
	if (len && buf[len - 1] == '\r')
		len--;
	buf[len] = 0;
	return buf;
}

static int serve(void)
{
	char *line;
	int closed = 0;

	while (!gc_stop_requested && (line = read_line(stdin))) {
		cJSON *req, *id = NULL, *result = NULL, *out;
		const char *op;
		int rc;

		if (!line[strspn(line, " \t")]) {
			free(line);
			continue;
		}
		gc_clear_error();
		req = cJSON_Parse(line);
		free(line);
		if (!cJSON_IsObject(req)) {
			gc_fail("invalid", "a request must be one JSON object per line");
			out = response(cJSON_IsObject(req) ? NULL : NULL, -1, NULL);
			cJSON_AddItemToObject(out, "id", cJSON_CreateNull());
			gc_emit(out);
			cJSON_Delete(out);
			cJSON_Delete(req);
			continue;
		}
		id = cJSON_GetObjectItemCaseSensitive(req, "id");
		op = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(req, "op"));
		if (!op) {
			rc = gc_fail("invalid", "no op");
		} else {
			gc_progress_begin(id);
			rc = dispatch(op, req, &result, 1);
			gc_progress_end();
		}
		out = response(id ? id : NULL, rc, rc ? NULL : result);
		if (!id)
			cJSON_AddItemToObject(out, "id", cJSON_CreateNull());
		gc_emit(out);
		cJSON_Delete(out);
		closed = op && !strcmp(op, "close") && !rc;
		cJSON_Delete(req);
		if (closed)
			break;
	}
	if (!closed && quiet_close()) {
		fprintf(stderr, "gizlet-card: %s\n", gc_err.message);
		return 1;
	}
	return 0;
}

static int one_shot(const char *op, const char *json)
{
	cJSON *args = NULL, *result = NULL, *out;
	int rc;

	gc_clear_error();
	if (json) {
		args = cJSON_Parse(json);
		if (!cJSON_IsObject(args))
			rc = gc_fail("invalid", "the argument must be a JSON object");
		else
			rc = dispatch(op, args, &result, 0);
	} else {
		args = cJSON_CreateObject();
		rc = dispatch(op, args, &result, 0);
	}
	if (strcmp(op, "close") && strcmp(op, "grow")) {
		struct gc_error saved = gc_err;

		if (quiet_close() && !rc) {
			rc = -1;
			cJSON_Delete(result);
			result = NULL;
		} else {
			gc_err = saved;
		}
	}
	out = response(NULL, rc, rc ? NULL : result);
	gc_emit(out);
	cJSON_Delete(out);
	cJSON_Delete(args);
	return rc ? 1 : 0;
}

static int parse_number(const char *s, long long *out)
{
	char *end;
	long long v;

	errno = 0;
	v = strtoll(s, &end, 10);
	if (errno || end == s || *end || v < 0)
		return -1;
	*out = v;
	return 0;
}

static int run(int argc, char **argv)
{
	int i;
	long long v;
	const char *command = NULL, *json = NULL;

	gc_install_signal_handlers();
	initialize_ext2_error_table();
	for (i = 1; i < argc; i++) {
		const char *a = argv[i];

		if (command) {
			if (!strcmp(command, "grow") &&
			    !strcmp(a, "--target-bytes") && i + 1 < argc) {
				if (parse_number(argv[++i], &v) || v <= 0) {
					fputs(usage, stderr);
					return 2;
				}
				gc_opt.target_bytes = v;
				gc_opt.has_target_bytes = 1;
			} else if (!strcmp(command, "grow") &&
				   !strncmp(a, "--target-bytes=", 15)) {
				if (parse_number(a + 15, &v) || v <= 0) {
					fputs(usage, stderr);
					return 2;
				}
				gc_opt.target_bytes = v;
				gc_opt.has_target_bytes = 1;
			} else if (!strcmp(command, "grow") &&
				   !strcmp(a, "--create-exfat-p4")) {
				gc_opt.create_exfat_p4 = 1;
			} else if (!strcmp(command, "grow") && a[0] == '-') {
				fputs(usage, stderr);
				return 2;
			} else {
				if (json) {
					fputs(usage, stderr);
					return 2;
				}
				json = a;
			}
		} else if (!strcmp(a, "--device") && i + 1 < argc) {
			gc_opt.device = argv[++i];
		} else if (!strncmp(a, "--device=", 9)) {
			gc_opt.device = a + 9;
		} else if (!strcmp(a, "--fd") && i + 1 < argc) {
			if (parse_number(argv[++i], &v) || v > 65535) {
				fputs(usage, stderr);
				return 2;
			}
			gc_opt.fd = (int) v;
		} else if (!strcmp(a, "--handle") && i + 1 < argc) {
			/* A HANDLE value; Windows keeps them below 2^32 and
			 * multiples of 4. */
			if (parse_number(argv[++i], &v) || !v || v > 0xffffffffLL ||
			    (v & 3)) {
				fputs(usage, stderr);
				return 2;
			}
			gc_opt.handle = v;
		} else if (!strcmp(a, "--offset") && i + 1 < argc) {
			if (parse_number(argv[++i], &v)) {
				fputs(usage, stderr);
				return 2;
			}
			gc_opt.offset = v;
			gc_opt.has_offset = 1;
		} else if (!strcmp(a, "--target-bytes") && i + 1 < argc) {
			if (parse_number(argv[++i], &v) || v <= 0) {
				fputs(usage, stderr);
				return 2;
			}
			gc_opt.target_bytes = v;
			gc_opt.has_target_bytes = 1;
		} else if (!strncmp(a, "--target-bytes=", 15)) {
			if (parse_number(a + 15, &v) || v <= 0) {
				fputs(usage, stderr);
				return 2;
			}
			gc_opt.target_bytes = v;
			gc_opt.has_target_bytes = 1;
		} else if (!strcmp(a, "--create-exfat-p4")) {
			gc_opt.create_exfat_p4 = 1;
		} else if (!strcmp(a, "--any-uuid")) {
			gc_opt.any_uuid = 1;
		} else if (!strcmp(a, "--version")) {
			printf("gizlet-card %s\n", GC_VERSION);
			return 0;
		} else if (!strcmp(a, "--help") || !strcmp(a, "-h")) {
			fputs(usage, stdout);
			return 0;
		} else if (a[0] == '-') {
			fputs(usage, stderr);
			return 2;
		} else {
			command = a;
		}
	}
	if (!command || (gc_opt.device != NULL) + (gc_opt.fd >= 0) +
			(gc_opt.handle >= 0) > 1) {
		fputs(usage, stderr);
		return 2;
	}
	if ((gc_opt.has_target_bytes || gc_opt.create_exfat_p4) &&
	    strcmp(command, "grow")) {
		fputs(usage, stderr);
		return 2;
	}
	if (!strcmp(command, "serve")) {
		if (json) {
			fputs(usage, stderr);
			return 2;
		}
		return serve();
	}
	return one_shot(command, json);
}

#ifdef _WIN32
int wmain(int argc, wchar_t **wargv)
{
	char **argv = gc_xmalloc((argc + 1) * sizeof(char *));
	int i;

	for (i = 0; i < argc; i++) {
		int n = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, NULL, 0, NULL, NULL);

		argv[i] = gc_xmalloc(n > 0 ? n : 1);
		if (n > 0)
			WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, argv[i], n, NULL, NULL);
		else
			argv[i][0] = 0;
	}
	argv[argc] = NULL;
	_setmode(_fileno(stdin), _O_BINARY);
	_setmode(_fileno(stdout), _O_BINARY);
	return run(argc, argv);
}
#else
int main(int argc, char **argv)
{
	return run(argc, argv);
}
#endif
