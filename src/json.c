/*
 * gizlet-card: JSON as the handheld's launcher reads and writes it.
 *
 * The launcher parses manifest.json, origins.json and pending.json with
 * serde_json 1.0 and writes origins.json and pending.json with it, so this
 * parser accepts exactly the JSON serde_json accepts (strict grammar, no
 * leading zeros, no trailing commas, no control characters in strings, at
 * most 127 nested containers) and records what only some readers refuse:
 * lone UTF-16 surrogates in \u escapes and invalid UTF-8 inside strings.
 * Numbers are classified as serde_json classifies them (u64, i64 or f64,
 * with -0 and integers beyond 64 bits as f64), and the writer formats them
 * and escapes strings as serde_json does, compact or pretty.
 *
 * Copyright (C) 2026 Gizlet contributors. GPL-2.0; see LICENSE.
 */
#include "gc.h"

#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

struct parser {
	const unsigned char *p, *end;
	int depth;			/* containers open */
	int bad_number;			/* the number just read is out of range */
	char *err;
	size_t errlen;
};

static int fail(struct parser *ps, const char *what)
{
	if (ps->err && !ps->err[0])
		snprintf(ps->err, ps->errlen, "%s", what);
	return -1;
}

static struct jv *new_value(int type)
{
	struct jv *v = calloc(1, sizeof(*v));

	if (!v) {
		fputs("gizlet-card: out of memory\n", stderr);
		exit(1);
	}
	v->type = type;
	return v;
}

void json_free(struct jv *v)
{
	size_t i;

	if (!v)
		return;
	for (i = 0; i < v->n; i++) {
		json_free(v->items[i]);
		if (v->keys)
			json_free(v->keys[i]);
	}
	free(v->items);
	free(v->keys);
	free(v->str);
	free(v);
}

static void skip_ws(struct parser *ps)
{
	while (ps->p < ps->end && (*ps->p == ' ' || *ps->p == '\t' ||
				   *ps->p == '\n' || *ps->p == '\r'))
		ps->p++;
}

static int literal(struct parser *ps, const char *word)
{
	size_t n = strlen(word);

	if ((size_t) (ps->end - ps->p) < n || memcmp(ps->p, word, n))
		return fail(ps, "expected value");
	ps->p += n;
	return 0;
}

/* ---- strings ---- */

static void sb_add(struct sbuf *b, const void *data, size_t n)
{
	if (b->len + n + 1 > b->cap) {
		b->cap = (b->len + n + 1) * 2;
		b->s = realloc(b->s, b->cap);
		if (!b->s) {
			fputs("gizlet-card: out of memory\n", stderr);
			exit(1);
		}
	}
	memcpy(b->s + b->len, data, n);
	b->len += n;
	b->s[b->len] = 0;
}

/* UTF-8, or WTF-8 for a lone surrogate. */
static void sb_codepoint(struct sbuf *b, unsigned long c)
{
	unsigned char u[4];
	size_t n;

	if (c < 0x80) {
		u[0] = (unsigned char) c;
		n = 1;
	} else if (c < 0x800) {
		u[0] = (unsigned char) (0xC0 | c >> 6);
		u[1] = (unsigned char) (0x80 | (c & 0x3F));
		n = 2;
	} else if (c < 0x10000) {
		u[0] = (unsigned char) (0xE0 | c >> 12);
		u[1] = (unsigned char) (0x80 | (c >> 6 & 0x3F));
		u[2] = (unsigned char) (0x80 | (c & 0x3F));
		n = 3;
	} else {
		u[0] = (unsigned char) (0xF0 | c >> 18);
		u[1] = (unsigned char) (0x80 | (c >> 12 & 0x3F));
		u[2] = (unsigned char) (0x80 | (c >> 6 & 0x3F));
		u[3] = (unsigned char) (0x80 | (c & 0x3F));
		n = 4;
	}
	sb_add(b, u, n);
}

static int hex4(struct parser *ps, unsigned *out)
{
	unsigned v = 0;
	int i;

	if (ps->end - ps->p < 4)
		return fail(ps, "EOF while parsing a string");
	for (i = 0; i < 4; i++) {
		unsigned char c = ps->p[i];

		v <<= 4;
		if (c >= '0' && c <= '9')
			v |= c - '0';
		else if (c >= 'a' && c <= 'f')
			v |= c - 'a' + 10;
		else if (c >= 'A' && c <= 'F')
			v |= c - 'A' + 10;
		else
			return fail(ps, "invalid escape");
	}
	ps->p += 4;
	*out = v;
	return 0;
}

static int parse_string(struct parser *ps, struct jv *v)
{
	struct sbuf b = { NULL, 0, 0 };
	const unsigned char *run;

	sb_add(&b, "", 0);
	ps->p++;				/* the opening quote */
	for (;;) {
		run = ps->p;
		while (ps->p < ps->end && *ps->p != '"' && *ps->p != '\\' &&
		       *ps->p >= 0x20)
			ps->p++;
		if (ps->p > run) {
			if (!gc_utf8_valid((const char *) run, ps->p - run))
				v->str_flags |= JS_BAD_UTF8;
			sb_add(&b, run, ps->p - run);
		}
		if (ps->p == ps->end) {
			free(b.s);
			return fail(ps, "EOF while parsing a string");
		}
		if (*ps->p == '"') {
			ps->p++;
			break;
		}
		if (*ps->p < 0x20) {
			free(b.s);
			return fail(ps, "control character (\\u0000-\\u001F) found while parsing a string");
		}
		/* An escape. */
		ps->p++;
		if (ps->p == ps->end) {
			free(b.s);
			return fail(ps, "EOF while parsing a string");
		}
		switch (*ps->p++) {
		case '"': sb_add(&b, "\"", 1); break;
		case '\\': sb_add(&b, "\\", 1); break;
		case '/': sb_add(&b, "/", 1); break;
		case 'b': sb_add(&b, "\b", 1); break;
		case 'f': sb_add(&b, "\f", 1); break;
		case 'n': sb_add(&b, "\n", 1); break;
		case 'r': sb_add(&b, "\r", 1); break;
		case 't': sb_add(&b, "\t", 1); break;
		case 'u': {
			unsigned n, n2;

			if (hex4(ps, &n)) {
				free(b.s);
				return -1;
			}
			for (;;) {
				if (n >= 0xDC00 && n <= 0xDFFF) {
					v->str_flags |= JS_LONE_SURROGATE;
					sb_codepoint(&b, n);
					break;
				}
				if (n < 0xD800 || n > 0xDBFF) {
					sb_codepoint(&b, n);
					break;
				}
				/* A leading surrogate: a trailing one must follow. */
				if (ps->end - ps->p < 2 || ps->p[0] != '\\' || ps->p[1] != 'u') {
					v->str_flags |= JS_LONE_SURROGATE;
					sb_codepoint(&b, n);
					break;
				}
				ps->p += 2;
				if (hex4(ps, &n2)) {
					free(b.s);
					return -1;
				}
				if (n2 >= 0xDC00 && n2 <= 0xDFFF) {
					sb_codepoint(&b, 0x10000 + ((unsigned long) (n - 0xD800) << 10) +
						     (n2 - 0xDC00));
					break;
				}
				v->str_flags |= JS_LONE_SURROGATE;
				sb_codepoint(&b, n);
				n = n2;
			}
			break;
		}
		default:
			free(b.s);
			return fail(ps, "invalid escape");
		}
	}
	v->str = b.s;
	v->len = b.len;
	return 0;
}

/* ---- numbers ---- */

/*
 * serde_json 1.0 without its float_roundtrip feature (the launcher's build):
 * a significand of up to 64 bits, digits past that dropped, scaled by a
 * power of ten in one multiplication or division. Not always the nearest
 * double, but the one the launcher reads.
 */
static double pow10_tab[309];

/* Deeper than this a document is refused outright (the C stack). */
#define MAX_NESTING 1024

#define OVERFLOW_U64(a, d) ((a) >= ~0ULL / 10 && ((a) > ~0ULL / 10 || (d) > ~0ULL % 10))
#define OVERFLOW_I32(a, d) ((a) >= INT_MAX / 10 && ((a) > INT_MAX / 10 || (d) > INT_MAX % 10))

static int is_digit_at(struct parser *ps)
{
	return ps->p < ps->end && *ps->p >= '0' && *ps->p <= '9';
}

static int from_parts(struct parser *ps, int positive, unsigned long long sig, int exponent,
		      double *out)
{
	double f = (double) sig;

	if (pow10_tab[0] == 0) {
		int i;
		char t[8];

		for (i = 0; i < 309; i++) {
			snprintf(t, sizeof(t), "1e%d", i);
			pow10_tab[i] = strtod(t, NULL);
		}
	}
	for (;;) {
		unsigned idx = exponent >= 0 ? (unsigned) exponent :
			       exponent == INT_MIN ? UINT_MAX : (unsigned) -exponent;

		if (idx < 309) {
			if (exponent >= 0) {
				f *= pow10_tab[idx];
				if (isinf(f))
					ps->bad_number = 1;
			} else {
				f /= pow10_tab[idx];
			}
			break;
		}
		if (f == 0.0)
			break;
		if (exponent >= 0) {
			ps->bad_number = 1;
			f = HUGE_VAL;
			break;
		}
		f /= 1e308;
		exponent += 308;
	}
	*out = positive ? f : -f;
	return 0;
}

static int parse_exponent(struct parser *ps, int positive, unsigned long long sig, int start,
			  double *out)
{
	int positive_exp = 1, exp;

	ps->p++;
	if (ps->p < ps->end && *ps->p == '+') {
		ps->p++;
	} else if (ps->p < ps->end && *ps->p == '-') {
		ps->p++;
		positive_exp = 0;
	}
	if (ps->p == ps->end)
		return fail(ps, "EOF while parsing a value");
	if (!is_digit_at(ps))
		return fail(ps, "invalid number");
	exp = *ps->p++ - '0';
	while (is_digit_at(ps)) {
		int d = *ps->p++ - '0';

		if (OVERFLOW_I32(exp, d)) {
			while (is_digit_at(ps))
				ps->p++;
			if (sig != 0 && positive_exp) {
				ps->bad_number = 1;
				*out = positive ? HUGE_VAL : -HUGE_VAL;
				return 0;
			}
			*out = positive ? 0.0 : -0.0;
			return 0;
		}
		exp = exp * 10 + d;
	}
	if (positive_exp)
		exp = start > INT_MAX - exp ? INT_MAX : start + exp;
	else
		exp = start < INT_MIN + exp ? INT_MIN : start - exp;
	return from_parts(ps, positive, sig, exp, out);
}

static int parse_decimal(struct parser *ps, int positive, unsigned long long sig, int before,
			 double *out)
{
	int after = 0;

	ps->p++;
	while (is_digit_at(ps)) {
		unsigned d = *ps->p - '0';

		if (OVERFLOW_U64(sig, d)) {
			while (is_digit_at(ps))
				ps->p++;
			if (ps->p < ps->end && (*ps->p == 'e' || *ps->p == 'E'))
				return parse_exponent(ps, positive, sig, before + after, out);
			return from_parts(ps, positive, sig, before + after, out);
		}
		ps->p++;
		sig = sig * 10 + d;
		after--;
	}
	if (after == 0)
		return fail(ps, ps->p == ps->end ? "EOF while parsing a value" : "invalid number");
	if (ps->p < ps->end && (*ps->p == 'e' || *ps->p == 'E'))
		return parse_exponent(ps, positive, sig, before + after, out);
	return from_parts(ps, positive, sig, before + after, out);
}

static int parse_number(struct parser *ps, struct jv *v)
{
	int positive = 1, exponent = 0;
	unsigned long long sig = 0;
	unsigned char c;

	v->numkind = JN_F64;
	if (*ps->p == '-') {
		positive = 0;
		ps->p++;
	}
	if (ps->p == ps->end)
		return fail(ps, "EOF while parsing a value");
	c = *ps->p++;
	if (c == '0') {
		if (is_digit_at(ps))
			return fail(ps, "invalid number");
	} else if (c >= '1' && c <= '9') {
		sig = c - '0';
		while (is_digit_at(ps)) {
			unsigned d = *ps->p - '0';

			if (OVERFLOW_U64(sig, d)) {
				/* A long integer: its further digits only scale it. */
				while (is_digit_at(ps)) {
					ps->p++;
					exponent++;
				}
				if (ps->p < ps->end && *ps->p == '.')
					return parse_decimal(ps, positive, sig, exponent, &v->f);
				if (ps->p < ps->end && (*ps->p == 'e' || *ps->p == 'E'))
					return parse_exponent(ps, positive, sig, exponent, &v->f);
				return from_parts(ps, positive, sig, exponent, &v->f);
			}
			ps->p++;
			sig = sig * 10 + d;
		}
	} else {
		return fail(ps, "invalid number");
	}
	if (ps->p < ps->end && *ps->p == '.')
		return parse_decimal(ps, positive, sig, 0, &v->f);
	if (ps->p < ps->end && (*ps->p == 'e' || *ps->p == 'E'))
		return parse_exponent(ps, positive, sig, 0, &v->f);
	if (positive) {
		v->numkind = JN_U64;
		v->u = sig;
		return 0;
	}
	/* -0 and what does not fit an i64 are floats. */
	if ((long long) (0 - sig) < 0) {
		v->numkind = JN_I64;
		v->i = (long long) (0 - sig);
		return 0;
	}
	v->f = -(double) sig;
	return 0;
}

/* ---- values ---- */

static struct jv *parse_value(struct parser *ps);

static void push(struct jv *v, struct jv *key, struct jv *item, size_t *cap)
{
	if (v->n == *cap) {
		*cap = *cap ? *cap * 2 : 8;
		v->items = realloc(v->items, *cap * sizeof(*v->items));
		if (v->type == JV_OBJ)
			v->keys = realloc(v->keys, *cap * sizeof(*v->keys));
		if (!v->items || (v->type == JV_OBJ && !v->keys)) {
			fputs("gizlet-card: out of memory\n", stderr);
			exit(1);
		}
	}
	if (v->type == JV_OBJ)
		v->keys[v->n] = key;
	v->items[v->n++] = item;
}

static struct jv *parse_container(struct parser *ps, int type)
{
	struct jv *v = new_value(type);
	size_t cap = 0;
	char close = type == JV_ARR ? ']' : '}';

	/* serde_json refuses a 128th nested container in what it reads, not
	 * in what it skips (an unknown field): such values are marked. */
	if (++ps->depth > MAX_NESTING) {
		fail(ps, "recursion limit exceeded");
		json_free(v);
		return NULL;
	}
	if (ps->depth > 127)
		v->str_flags |= JS_TOO_DEEP;
	ps->p++;
	skip_ws(ps);
	if (ps->p < ps->end && *ps->p == close) {
		ps->p++;
		ps->depth--;
		return v;
	}
	for (;;) {
		struct jv *key = NULL, *item;

		skip_ws(ps);
		if (type == JV_OBJ) {
			if (ps->p == ps->end || *ps->p != '"') {
				fail(ps, "key must be a string");
				goto bad;
			}
			key = new_value(JV_STR);
			if (parse_string(ps, key)) {
				json_free(key);
				goto bad;
			}
			skip_ws(ps);
			if (ps->p == ps->end || *ps->p != ':') {
				json_free(key);
				fail(ps, "expected `:`");
				goto bad;
			}
			ps->p++;
		}
		item = parse_value(ps);
		if (!item) {
			json_free(key);
			goto bad;
		}
		push(v, key, item, &cap);
		skip_ws(ps);
		if (ps->p < ps->end && *ps->p == ',') {
			ps->p++;
			skip_ws(ps);
			/* serde_json refuses a trailing comma. */
			if (ps->p < ps->end && *ps->p == close) {
				fail(ps, "trailing comma");
				goto bad;
			}
			continue;
		}
		if (ps->p < ps->end && *ps->p == close) {
			ps->p++;
			ps->depth--;
			return v;
		}
		fail(ps, type == JV_ARR ? "expected `,` or `]`" : "expected `,` or `}`");
		goto bad;
	}
bad:
	json_free(v);
	return NULL;
}

static struct jv *parse_value(struct parser *ps)
{
	struct jv *v;

	skip_ws(ps);
	if (ps->p == ps->end) {
		fail(ps, "EOF while parsing a value");
		return NULL;
	}
	switch (*ps->p) {
	case 'n':
		if (literal(ps, "null"))
			return NULL;
		return new_value(JV_NULL);
	case 't':
		if (literal(ps, "true"))
			return NULL;
		v = new_value(JV_BOOL);
		v->boolean = 1;
		return v;
	case 'f':
		if (literal(ps, "false"))
			return NULL;
		return new_value(JV_BOOL);
	case '"':
		v = new_value(JV_STR);
		if (parse_string(ps, v)) {
			json_free(v);
			return NULL;
		}
		return v;
	case '[':
		return parse_container(ps, JV_ARR);
	case '{':
		return parse_container(ps, JV_OBJ);
	default:
		if (*ps->p == '-' || (*ps->p >= '0' && *ps->p <= '9')) {
			v = new_value(JV_NUM);
			if (parse_number(ps, v)) {
				json_free(v);
				return NULL;
			}
			if (ps->bad_number)
				v->str_flags |= JS_BAD_NUMBER;
			ps->bad_number = 0;
			return v;
		}
		fail(ps, "expected value");
		return NULL;
	}
}

struct jv *json_parse(const void *text, size_t len, char *err, size_t errlen)
{
	struct parser ps;
	struct jv *v;

	ps.p = text;
	ps.end = ps.p + len;
	ps.depth = 0;
	ps.bad_number = 0;
	ps.err = err;
	ps.errlen = errlen;
	if (err && errlen)
		err[0] = 0;
	v = parse_value(&ps);
	if (!v)
		return NULL;
	skip_ws(&ps);
	if (ps.p != ps.end) {
		fail(&ps, "trailing characters");
		json_free(v);
		return NULL;
	}
	return v;
}

int json_is_string(const struct jv *v)
{
	return v && v->type == JV_STR && !(v->str_flags & (JS_LONE_SURROGATE | JS_BAD_UTF8));
}

int json_key_is(const struct jv *key, const char *name)
{
	return key->len == strlen(name) && !memcmp(key->str, name, key->len);
}

/* Whether every string in v, keys included, is valid Unicode: what
 * deserializing it as a serde_json Value requires. */
int json_valid_value(const struct jv *v)
{
	size_t i;

	if (v->str_flags & (JS_BAD_NUMBER | JS_TOO_DEEP))
		return 0;
	if (v->type == JV_STR)
		return json_is_string(v);
	for (i = 0; i < v->n; i++) {
		if (v->keys && !json_is_string(v->keys[i]))
			return 0;
		if (!json_valid_value(v->items[i]))
			return 0;
	}
	return 1;
}

struct jv *json_copy(const struct jv *v)
{
	struct jv *c = new_value(v->type);
	size_t i, cap = 0;

	c->boolean = v->boolean;
	c->numkind = v->numkind;
	c->u = v->u;
	c->i = v->i;
	c->f = v->f;
	c->str_flags = v->str_flags;
	c->ordered = v->ordered;
	if (v->str) {
		c->str = gc_xmalloc(v->len + 1);
		memcpy(c->str, v->str, v->len + 1);
		c->len = v->len;
	}
	for (i = 0; i < v->n; i++)
		push(c, v->keys ? json_copy(v->keys[i]) : NULL, json_copy(v->items[i]), &cap);
	return c;
}

struct jv *json_new_stringn(const char *s, size_t len)
{
	struct jv *v = new_value(JV_STR);

	v->len = len;
	v->str = gc_xmalloc(len + 1);
	memcpy(v->str, s, len);
	v->str[len] = 0;
	return v;
}

struct jv *json_new_string(const char *s)
{
	return json_new_stringn(s, strlen(s));
}

struct jv *json_new_object(int ordered)
{
	struct jv *v = new_value(JV_OBJ);

	v->ordered = ordered;
	return v;
}

struct jv *json_new_array(void)
{
	return new_value(JV_ARR);
}

/* Appends key (a string; NULL in an array) and item, both owned from now on. */
void json_push(struct jv *obj, struct jv *key, struct jv *item)
{
	obj->items = realloc(obj->items, (obj->n + 1) * sizeof(*obj->items));
	if (obj->type == JV_OBJ)
		obj->keys = realloc(obj->keys, (obj->n + 1) * sizeof(*obj->keys));
	if (!obj->items || (obj->type == JV_OBJ && !obj->keys)) {
		fputs("gizlet-card: out of memory\n", stderr);
		exit(1);
	}
	if (obj->type == JV_OBJ)
		obj->keys[obj->n] = key;
	obj->items[obj->n++] = item;
}

struct jv *json_get(const struct jv *obj, const char *key)
{
	size_t i;

	if (!obj || obj->type != JV_OBJ)
		return NULL;
	for (i = obj->n; i-- > 0;)
		if (json_key_is(obj->keys[i], key))
			return obj->items[i];
	return NULL;
}

struct jv *json_new_null(void)
{
	return new_value(JV_NULL);
}

struct jv *json_new_bool(int b)
{
	struct jv *v = new_value(JV_BOOL);

	v->boolean = !!b;
	return v;
}

struct jv *json_new_u64(unsigned long long u)
{
	struct jv *v = new_value(JV_NUM);

	v->numkind = JN_U64;
	v->u = u;
	return v;
}

/* ---- output, as serde_json writes it ---- */

static void out_string(struct sbuf *b, const char *s, size_t len)
{
	static const char hex[] = "0123456789abcdef";
	size_t i, start = 0;

	sb_add(b, "\"", 1);
	for (i = 0; i < len; i++) {
		unsigned char c = (unsigned char) s[i];
		char esc[7];
		size_t n = 2;

		if (c >= 0x20 && c != '"' && c != '\\')
			continue;
		sb_add(b, s + start, i - start);
		start = i + 1;
		esc[0] = '\\';
		switch (c) {
		case '"': esc[1] = '"'; break;
		case '\\': esc[1] = '\\'; break;
		case '\b': esc[1] = 'b'; break;
		case '\f': esc[1] = 'f'; break;
		case '\n': esc[1] = 'n'; break;
		case '\r': esc[1] = 'r'; break;
		case '\t': esc[1] = 't'; break;
		default:
			esc[1] = 'u';
			esc[2] = '0';
			esc[3] = '0';
			esc[4] = hex[c >> 4];
			esc[5] = hex[c & 15];
			n = 6;
		}
		sb_add(b, esc, n);
	}
	sb_add(b, s + start, len - start);
	sb_add(b, "\"", 1);
}

/* sci (printf's %.*e of v) moved one unit in its last digit to the other
 * side of v; 1 when that reads back as v. */
static int other_neighbour(char *sci, double v)
{
	char t[40], *e = strchr(sci, 'e'), *d;
	int up = strtod(sci, NULL) < v, exp;

	if (!e)
		return 0;
	memcpy(t, sci, (size_t) (e - sci));
	t[e - sci] = 0;
	exp = atoi(e + 1);
	if (v < 0)
		up = !up;	/* the digits move away from zero */
	for (d = t + strlen(t) - 1; d >= t; d--) {
		if (*d == '.' || *d == '-')
			continue;
		if (up) {
			if (*d < '9') {
				(*d)++;
				break;
			}
			*d = '0';
		} else {
			if (*d > '0') {
				(*d)--;
				break;
			}
			*d = '9';
		}
	}
	if (d < t)
		return 0;	/* past a power of ten: not a neighbour of this length */
	{
		char *first = t[0] == '-' ? t + 1 : t;

		if (*first == '0')
			return 0;
	}
	snprintf(t + strlen(t), sizeof(t) - strlen(t), "e%d", exp);
	if (strtod(t, NULL) != v)
		return 0;
	strcpy(sci, t);
	return 1;
}

/* The shortest decimal that reads back as v, laid out as the zmij crate
 * (serde_json's) lays it out: fixed for exponents -5 to 15, else d.ddde±x. */
static void out_f64(struct sbuf *b, double v)
{
	char sci[40], digits[24], out[64];
	int p, e, k, len = 0, o = 0, i;
	char *s;

	if (v == 0) {
		sb_add(b, signbit(v) ? "-0.0" : "0.0", signbit(v) ? 4 : 3);
		return;
	}
	/* The fewest digits that read back as v (ryu's interval), the
	 * nearest such string: printf's rounding, else the neighbour on the
	 * other side of v. */
	for (p = 1; p <= 17; p++) {
		snprintf(sci, sizeof(sci), "%.*e", p - 1, v);
		if (strtod(sci, NULL) == v)
			break;
		if (other_neighbour(sci, v))
			break;
	}
	s = sci;
	if (*s == '-') {
		out[o++] = '-';
		s++;
	}
	for (; *s && *s != 'e'; s++)
		if (*s != '.')
			digits[len++] = *s;
	while (len > 1 && digits[len - 1] == '0')
		len--;
	digits[len] = 0;
	e = atoi(s + 1);		/* v = d.ddd x 10^e */
	k = e + 1;			/* where the decimal point goes */
	if (k >= len && k <= 16) {
		memcpy(out + o, digits, len);
		o += len;
		for (i = len; i < k; i++)
			out[o++] = '0';
		memcpy(out + o, ".0", 2);
		o += 2;
	} else if (k > 0 && k <= 16) {
		memcpy(out + o, digits, k);
		o += k;
		out[o++] = '.';
		memcpy(out + o, digits + k, len - k);
		o += len - k;
	} else if (k > -5 && k <= 0) {
		out[o++] = '0';
		out[o++] = '.';
		for (i = k; i < 0; i++)
			out[o++] = '0';
		memcpy(out + o, digits, len);
		o += len;
	} else {
		out[o++] = digits[0];
		if (len > 1) {
			out[o++] = '.';
			memcpy(out + o, digits + 1, len - 1);
			o += len - 1;
		}
		/* zmij, which serde_json 1.0.154 formats with, signs the exponent. */
		o += snprintf(out + o, sizeof(out) - o, "e%+d", k - 1);
	}
	sb_add(b, out, o);
}

static void indent(struct sbuf *b, int level)
{
	int i;

	for (i = 0; i < level; i++)
		sb_add(b, "  ", 2);
}

static int cmp_keys(const struct jv *a, const struct jv *b)
{
	size_t n = a->len < b->len ? a->len : b->len;
	int c = memcmp(a->str, b->str, n);

	return c ? c : (a->len > b->len) - (a->len < b->len);
}

/* An object's entries as serde_json's Map holds them: by key, the last of
 * equal keys. */
static size_t sorted_entries(const struct jv *v, size_t *order)
{
	size_t i, j, n = 0;

	for (i = 0; i < v->n; i++) {
		int dup = 0;

		for (j = i + 1; j < v->n; j++)
			if (!cmp_keys(v->keys[i], v->keys[j]))
				dup = 1;
		if (!dup)
			order[n++] = i;
	}
	/* Insertion sort: objects here are small. */
	for (i = 1; i < n; i++) {
		size_t x = order[i];

		for (j = i; j > 0 && cmp_keys(v->keys[order[j - 1]], v->keys[x]) > 0; j--)
			order[j] = order[j - 1];
		order[j] = x;
	}
	return n;
}

static void out_value(struct sbuf *b, const struct jv *v, int pretty, int level);

/* The object's entries sorted by key, the last of equal keys kept, and
 * marked ordered. */
void json_normalize(struct jv *obj)
{
	size_t *order = gc_xmalloc((obj->n ? obj->n : 1) * sizeof(*order));
	struct jv **keys = gc_xmalloc((obj->n ? obj->n : 1) * sizeof(*keys));
	struct jv **items = gc_xmalloc((obj->n ? obj->n : 1) * sizeof(*items));
	size_t n = sorted_entries(obj, order), i, j;

	for (i = 0; i < obj->n; i++) {
		int kept = 0;

		for (j = 0; j < n; j++)
			kept |= order[j] == i;
		if (!kept) {
			json_free(obj->keys[i]);
			json_free(obj->items[i]);
		}
	}
	for (i = 0; i < n; i++) {
		keys[i] = obj->keys[order[i]];
		items[i] = obj->items[order[i]];
	}
	memcpy(obj->keys, keys, n * sizeof(*keys));
	memcpy(obj->items, items, n * sizeof(*items));
	obj->n = n;
	obj->ordered = 1;
	free(order);
	free(keys);
	free(items);
}

/* An object's members, keys sorted or as given. */
void json_out_members(struct sbuf *b, const struct jv *const *keys,
		      const struct jv *const *items, size_t n, int pretty, int level)
{
	size_t i;

	sb_add(b, "{", 1);
	for (i = 0; i < n; i++) {
		if (i)
			sb_add(b, ",", 1);
		if (pretty) {
			sb_add(b, "\n", 1);
			indent(b, level + 1);
		}
		out_string(b, keys[i]->str, keys[i]->len);
		sb_add(b, pretty ? ": " : ":", pretty ? 2 : 1);
		out_value(b, items[i], pretty, level + 1);
	}
	if (pretty && n) {
		sb_add(b, "\n", 1);
		indent(b, level);
	}
	sb_add(b, "}", 1);
}

static void out_value(struct sbuf *b, const struct jv *v, int pretty, int level)
{
	char num[32];
	size_t i;

	switch (v->type) {
	case JV_NULL:
		sb_add(b, "null", 4);
		break;
	case JV_BOOL:
		sb_add(b, v->boolean ? "true" : "false", v->boolean ? 4 : 5);
		break;
	case JV_NUM:
		if (v->numkind == JN_U64)
			sb_add(b, num, snprintf(num, sizeof(num), "%llu", v->u));
		else if (v->numkind == JN_I64)
			sb_add(b, num, snprintf(num, sizeof(num), "%lld", v->i));
		else
			out_f64(b, v->f);
		break;
	case JV_STR:
		out_string(b, v->str, v->len);
		break;
	case JV_ARR:
		sb_add(b, "[", 1);
		for (i = 0; i < v->n; i++) {
			if (i)
				sb_add(b, ",", 1);
			if (pretty) {
				sb_add(b, "\n", 1);
				indent(b, level + 1);
			}
			out_value(b, v->items[i], pretty, level + 1);
		}
		if (pretty && v->n) {
			sb_add(b, "\n", 1);
			indent(b, level);
		}
		sb_add(b, "]", 1);
		break;
	case JV_OBJ: {
		size_t *order;

		if (v->ordered) {
			json_out_members(b, (const struct jv *const *) v->keys,
					 (const struct jv *const *) v->items, v->n, pretty, level);
			break;
		}
		order = gc_xmalloc((v->n ? v->n : 1) * sizeof(*order));
		const struct jv **keys = gc_xmalloc((v->n ? v->n : 1) * sizeof(*keys));
		const struct jv **items = gc_xmalloc((v->n ? v->n : 1) * sizeof(*items));
		size_t n = sorted_entries(v, order);

		for (i = 0; i < n; i++) {
			keys[i] = v->keys[order[i]];
			items[i] = v->items[order[i]];
		}
		json_out_members(b, keys, items, n, pretty, level);
		free(order);
		free(keys);
		free(items);
		break;
	}
	}
}

void json_out(struct sbuf *b, const struct jv *v, int pretty, int level)
{
	out_value(b, v, pretty, level);
}

void sbuf_add(struct sbuf *b, const void *data, size_t n)
{
	sb_add(b, data, n);
}

void sbuf_free(struct sbuf *b)
{
	free(b->s);
	b->s = NULL;
	b->len = b->cap = 0;
}
