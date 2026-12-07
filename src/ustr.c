/*
 * gizlet-card: strings as Rust's standard library treats them, for the
 * checks the launcher makes with str::trim, str::to_lowercase and
 * String::from_utf8_lossy.
 *
 * Copyright (C) 2026 Gizlet contributors. GPL-2.0; see LICENSE.
 */
#include "gc.h"

#include <stdlib.h>
#include <string.h>

#include "utf8proc.h"

/* The code point at s (valid UTF-8) and its length. */
size_t utf8_next(const unsigned char *s, size_t len, unsigned long *cp)
{
	if (!len)
		return 0;
	if (s[0] < 0x80) {
		*cp = s[0];
		return 1;
	}
	if (s[0] < 0xE0 && len >= 2) {
		*cp = (unsigned long) (s[0] & 0x1F) << 6 | (s[1] & 0x3F);
		return 2;
	}
	if (s[0] < 0xF0 && len >= 3) {
		*cp = (unsigned long) (s[0] & 0x0F) << 12 | (unsigned long) (s[1] & 0x3F) << 6 |
		      (s[2] & 0x3F);
		return 3;
	}
	if (len >= 4) {
		*cp = (unsigned long) (s[0] & 0x07) << 18 | (unsigned long) (s[1] & 0x3F) << 12 |
		      (unsigned long) (s[2] & 0x3F) << 6 | (s[3] & 0x3F);
		return 4;
	}
	*cp = 0xFFFD;
	return len;
}

/* char::is_whitespace: the White_Space property. */
int uni_white_space(unsigned long c)
{
	return (c >= 0x09 && c <= 0x0D) || c == 0x20 || c == 0x85 || c == 0xA0 ||
	       c == 0x1680 || (c >= 0x2000 && c <= 0x200A) || c == 0x2028 ||
	       c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000;
}

const char *rust_trim(const char *s, size_t len, size_t *out_len)
{
	const unsigned char *p = (const unsigned char *) s, *end = p + len;
	unsigned long c;
	size_t n;

	while (p < end && (n = utf8_next(p, end - p, &c)) && uni_white_space(c))
		p += n;
	/* Back over trailing white space: the last character's start. */
	while (end > p) {
		const unsigned char *q = end - 1;

		while (q > p && (*q & 0xC0) == 0x80)
			q--;
		utf8_next(q, end - q, &c);
		if (!uni_white_space(c))
			break;
		end = q;
	}
	*out_len = end - p;
	return (const char *) p;
}

/* ---- to_lowercase ---- */

struct range {
	unsigned long lo, hi;
};

/* PropList.txt: Other_Lowercase and Other_Uppercase, which with the Ll,
 * Lu and Lt categories make up Cased. */
static const struct range other_case[] = {
	{ 0x00AA, 0x00AA }, { 0x00BA, 0x00BA }, { 0x02B0, 0x02B8 }, { 0x02C0, 0x02C1 },
	{ 0x02E0, 0x02E4 }, { 0x0345, 0x0345 }, { 0x037A, 0x037A }, { 0x10FC, 0x10FC },
	{ 0x1D2C, 0x1D6A }, { 0x1D78, 0x1D78 }, { 0x1D9B, 0x1DBF }, { 0x2071, 0x2071 },
	{ 0x207F, 0x207F }, { 0x2090, 0x209C }, { 0x2160, 0x217F }, { 0x24B6, 0x24E9 },
	{ 0x2C7C, 0x2C7D }, { 0xA69C, 0xA69D }, { 0xA770, 0xA770 }, { 0xA7F2, 0xA7F4 },
	{ 0xA7F8, 0xA7F9 }, { 0xAB5C, 0xAB5F }, { 0xAB69, 0xAB69 }, { 0x10780, 0x10780 },
	{ 0x10783, 0x10785 }, { 0x10787, 0x107B0 }, { 0x107B2, 0x107BA },
	{ 0x1E030, 0x1E06D }, { 0x1F130, 0x1F149 }, { 0x1F150, 0x1F169 },
	{ 0x1F170, 0x1F189 },
};

static int in_ranges(unsigned long c, const struct range *r, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++)
		if (c >= r[i].lo && c <= r[i].hi)
			return 1;
	return 0;
}

static int cased(unsigned long c)
{
	utf8proc_category_t cat = utf8proc_category((utf8proc_int32_t) c);

	return cat == UTF8PROC_CATEGORY_LU || cat == UTF8PROC_CATEGORY_LL ||
	       cat == UTF8PROC_CATEGORY_LT ||
	       in_ranges(c, other_case, sizeof(other_case) / sizeof(other_case[0]));
}

/* Case_Ignorable: Mn, Me, Cf, Lm, Sk, and Word_Break MidLetter, MidNumLet
 * and Single_Quote. */
static int case_ignorable(unsigned long c)
{
	static const unsigned long mid[] = {
		0x0027, 0x002E, 0x003A, 0x00B7, 0x0387, 0x055F, 0x05F4, 0x2018,
		0x2019, 0x2024, 0x2027, 0xFE13, 0xFE52, 0xFE55, 0xFF07, 0xFF0E,
		0xFF1A,
	};
	utf8proc_category_t cat = utf8proc_category((utf8proc_int32_t) c);
	size_t i;

	if (cat == UTF8PROC_CATEGORY_MN || cat == UTF8PROC_CATEGORY_ME ||
	    cat == UTF8PROC_CATEGORY_CF || cat == UTF8PROC_CATEGORY_LM ||
	    cat == UTF8PROC_CATEGORY_SK)
		return 1;
	for (i = 0; i < sizeof(mid) / sizeof(mid[0]); i++)
		if (c == mid[i])
			return 1;
	return 0;
}

/* Rust's case_ignorable_then_cased over the code points cps[from..to),
 * walking forward (step 1) or backward (step -1). */
static int ignorable_then_cased(const unsigned long *cps, long from, long to, int step)
{
	long i;

	for (i = from; step > 0 ? i < to : i >= to; i += step)
		if (!case_ignorable(cps[i]))
			return cased(cps[i]);
	return 0;
}

char *rust_lowercase(const char *s)
{
	size_t len = strlen(s), n = 0, i, o = 0;
	unsigned long *cps = gc_xmalloc((len + 1) * sizeof(*cps));
	char *out = gc_xmalloc(len * 3 + 4);
	const unsigned char *p = (const unsigned char *) s;

	while (i = utf8_next(p, len - (p - (const unsigned char *) s), &cps[n]), i) {
		p += i;
		n++;
	}
	for (i = 0; i < n; i++) {
		unsigned long c = cps[i], l;

		if (c == 0x0130) {
			/* SpecialCasing: i followed by a combining dot above. */
			o += utf8proc_encode_char('i', (utf8proc_uint8_t *) out + o);
			l = 0x0307;
		} else if (c == 0x03A3) {
			/* Final_Sigma: after a cased letter, not before one. */
			int final = ignorable_then_cased(cps, (long) i - 1, 0, -1) &&
				    !ignorable_then_cased(cps, (long) i + 1, (long) n, 1);

			l = final ? 0x03C2 : 0x03C3;
		} else {
			l = (unsigned long) utf8proc_tolower((utf8proc_int32_t) c);
		}
		o += utf8proc_encode_char((utf8proc_int32_t) l, (utf8proc_uint8_t *) out + o);
	}
	out[o] = 0;
	free(cps);
	return out;
}

/* ---- from_utf8_lossy ---- */

/* The length of the valid UTF-8 sequence at s, or 0 with *bad the length
 * of its maximal invalid prefix (at least 1). */
static size_t valid_seq(const unsigned char *s, size_t len, size_t *bad)
{
	unsigned char c = s[0], lo = 0x80, hi = 0xBF;
	size_t need, i;

	if (c < 0x80)
		return 1;
	if (c >= 0xC2 && c <= 0xDF)
		need = 1;
	else if (c >= 0xE0 && c <= 0xEF) {
		need = 2;
		if (c == 0xE0)
			lo = 0xA0;
		if (c == 0xED)
			hi = 0x9F;
	} else if (c >= 0xF0 && c <= 0xF4) {
		need = 3;
		if (c == 0xF0)
			lo = 0x90;
		if (c == 0xF4)
			hi = 0x8F;
	} else {
		*bad = 1;
		return 0;
	}
	for (i = 1; i <= need; i++) {
		unsigned char min = i == 1 ? lo : 0x80, max = i == 1 ? hi : 0xBF;

		if (i >= len || s[i] < min || s[i] > max) {
			*bad = i;
			return 0;
		}
	}
	return need + 1;
}

char *rust_lossy(const unsigned char *s, size_t len, size_t *out_len)
{
	char *out = gc_xmalloc(len * 3 + 1);
	size_t i = 0, o = 0;

	while (i < len) {
		size_t bad = 0, n = valid_seq(s + i, len - i, &bad);

		if (n) {
			memcpy(out + o, s + i, n);
			o += n;
			i += n;
		} else {
			memcpy(out + o, "\xEF\xBF\xBD", 3);
			o += 3;
			i += bad;
		}
	}
	out[o] = 0;
	*out_len = o;
	return out;
}

int rust_eq_ignore_ascii_case(const char *a, const char *b)
{
	for (; *a && *b; a++, b++) {
		unsigned char x = (unsigned char) *a, y = (unsigned char) *b;

		if (x >= 'A' && x <= 'Z')
			x += 32;
		if (y >= 'A' && y <= 'Z')
			y += 32;
		if (x != y)
			return 0;
	}
	return *a == *b;
}

int rust_utf8_ok(const void *s, size_t len)
{
	const unsigned char *p = s;
	size_t i = 0;

	while (i < len) {
		size_t bad, n = valid_seq(p + i, len - i, &bad);

		if (!n)
			return 0;
		i += n;
	}
	return 1;
}
