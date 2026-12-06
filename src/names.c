/*
 * gizlet-card: file names. NFC on the way in, Windows-safe names and
 * case-insensitive collision keys on the way out.
 *
 * Copyright (C) 2026 Gizlet contributors. GPL-2.0; see LICENSE.
 */
#include "gc.h"

#include <stdlib.h>
#include <string.h>

#include "utf8proc.h"

char *names_nfc(const char *s)
{
	if (!gc_utf8_valid(s, strlen(s)))
		return NULL;
	return (char *) utf8proc_NFC((const utf8proc_uint8_t *) s);
}

char *names_fold(const char *s)
{
	utf8proc_uint8_t *out = NULL;
	utf8proc_ssize_t n;

	n = utf8proc_map((const utf8proc_uint8_t *) s, 0, &out,
			 UTF8PROC_NULLTERM | UTF8PROC_STABLE |
			 UTF8PROC_COMPOSE | UTF8PROC_CASEFOLD);
	if (n < 0)
		return gc_strdup(s);
	return (char *) out;
}

int names_valid_component(const char *s)
{
	size_t n = strlen(s);

	if (n == 0 || n > 255)
		return 0;
	if (!strcmp(s, ".") || !strcmp(s, ".."))
		return 0;
	return strchr(s, '/') == NULL;
}

static int reserved_windows(const char *s)
{
	static const char *const names[] = { "CON", "PRN", "AUX", "NUL" };
	size_t n = strcspn(s, ".");
	char base[8];
	size_t i;

	/* Windows also ignores trailing spaces before the extension. */
	while (n > 0 && s[n - 1] == ' ')
		n--;
	if (n < 3 || n > 4)
		return 0;
	for (i = 0; i < n; i++)
		base[i] = (char) (s[i] >= 'a' && s[i] <= 'z' ? s[i] - 32 : s[i]);
	base[n] = 0;
	for (i = 0; i < 4; i++)
		if (!strcmp(base, names[i]))
			return 1;
	if (n == 4 && (!strncmp(base, "COM", 3) || !strncmp(base, "LPT", 3)) &&
	    base[3] >= '0' && base[3] <= '9')
		return 1;
	return 0;
}

char *names_windows(const char *s)
{
	size_t n = strlen(s), i;
	char *out = gc_xmalloc(n + 2);

	for (i = 0; i < n; i++) {
		unsigned char c = (unsigned char) s[i];

		if (c < 0x20 || strchr("\\:*?\"<>|", c))
			out[i] = '_';
		else
			out[i] = (char) c;
	}
	out[n] = 0;
	/* Windows drops trailing dots and spaces. */
	for (i = n; i > 0 && (out[i - 1] == '.' || out[i - 1] == ' '); i--)
		out[i - 1] = '_';
	if (reserved_windows(out)) {
		size_t base = strcspn(out, ".");

		memmove(out + base + 1, out + base, n - base + 1);
		out[base] = '_';
	}
	return out;
}

char *names_numbered(const char *name, unsigned n, int is_dir)
{
	const char *dot = is_dir ? NULL : strrchr(name, '.');
	size_t stem = dot && dot != name ? (size_t) (dot - name) : strlen(name);
	size_t len = strlen(name) + 16;
	char *out = gc_xmalloc(len);

	snprintf(out, len, "%.*s (%u)%s", (int) stem, name, n, name + stem);
	return out;
}
