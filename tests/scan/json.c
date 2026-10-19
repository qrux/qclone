/* json.c: see json.h. */
#include "json.h"

#include <math.h>

typedef struct {
	const char *s;
	size_t n, i;
	char *err;
} parser;

static void fail(parser *p, const char *what)
{
	if (p->err == NULL)
		p->err = xasprintf("%s at byte %zu", what, p->i);
}

static void ws(parser *p)
{
	while (p->i < p->n && (p->s[p->i] == ' ' || p->s[p->i] == '\t' || p->s[p->i] == '\n' || p->s[p->i] == '\r'))
		p->i++;
}

static jv *value(parser *p);

static void put_utf8(sbuf *b, uint32_t r)
{
	if (r < 0x80) {
		sb_addc(b, (char)r);
	} else if (r < 0x800) {
		sb_addc(b, (char)(0xC0 | r >> 6));
		sb_addc(b, (char)(0x80 | (r & 0x3F)));
	} else if (r < 0x10000) {
		sb_addc(b, (char)(0xE0 | r >> 12));
		sb_addc(b, (char)(0x80 | (r >> 6 & 0x3F)));
		sb_addc(b, (char)(0x80 | (r & 0x3F)));
	} else {
		sb_addc(b, (char)(0xF0 | r >> 18));
		sb_addc(b, (char)(0x80 | (r >> 12 & 0x3F)));
		sb_addc(b, (char)(0x80 | (r >> 6 & 0x3F)));
		sb_addc(b, (char)(0x80 | (r & 0x3F)));
	}
}

static int hex4(parser *p, uint32_t *out)
{
	if (p->i + 4 > p->n)
		return -1;
	uint32_t v = 0;
	for (int k = 0; k < 4; k++) {
		char c = p->s[p->i++];
		v <<= 4;
		if (c >= '0' && c <= '9')
			v |= (uint32_t)(c - '0');
		else if (c >= 'a' && c <= 'f')
			v |= (uint32_t)(c - 'a' + 10);
		else if (c >= 'A' && c <= 'F')
			v |= (uint32_t)(c - 'A' + 10);
		else
			return -1;
	}
	*out = v;
	return 0;
}

static char *string(parser *p, size_t *len)
{
	p->i++; /* the quote */
	sbuf b = {0};
	sb_add(&b, "");
	while (p->i < p->n && p->s[p->i] != '"') {
		char c = p->s[p->i++];
		if ((unsigned char)c < 0x20) {
			fail(p, "a control character in a string");
			break;
		}
		if (c != '\\') {
			sb_addc(&b, c);
			continue;
		}
		if (p->i >= p->n)
			break;
		c = p->s[p->i++];
		switch (c) {
		case '"':
		case '\\':
		case '/':
			sb_addc(&b, c);
			break;
		case 'b':
			sb_addc(&b, '\b');
			break;
		case 'f':
			sb_addc(&b, '\f');
			break;
		case 'n':
			sb_addc(&b, '\n');
			break;
		case 'r':
			sb_addc(&b, '\r');
			break;
		case 't':
			sb_addc(&b, '\t');
			break;
		case 'u': {
			uint32_t r;
			if (hex4(p, &r) != 0) {
				fail(p, "a bad \\u escape");
				break;
			}
			if (r >= 0xD800 && r < 0xDC00 && p->i + 6 <= p->n && p->s[p->i] == '\\' && p->s[p->i + 1] == 'u') {
				size_t save = p->i;
				p->i += 2;
				uint32_t lo;
				if (hex4(p, &lo) == 0 && lo >= 0xDC00 && lo < 0xE000)
					r = 0x10000 + ((r - 0xD800) << 10) + (lo - 0xDC00);
				else
					p->i = save;
			}
			put_utf8(&b, r);
			break;
		}
		default:
			fail(p, "a bad escape");
		}
	}
	if (p->i >= p->n)
		fail(p, "an unterminated string");
	else
		p->i++;
	*len = b.n;
	return sb_take(&b);
}

static jv *mk(jtype t)
{
	jv *v = xcalloc(1, sizeof *v);
	v->t = t;
	return v;
}

static jv *value(parser *p)
{
	ws(p);
	if (p->i >= p->n) {
		fail(p, "unexpected end");
		return NULL;
	}
	char c = p->s[p->i];
	if (c == '{' || c == '[') {
		bool obj = c == '{';
		jv *v = mk(obj ? J_OBJ : J_ARR);
		p->i++;
		ws(p);
		if (p->i < p->n && p->s[p->i] == (obj ? '}' : ']')) {
			p->i++;
			return v;
		}
		for (;;) {
			char *k = NULL;
			if (obj) {
				ws(p);
				if (p->i >= p->n || p->s[p->i] != '"') {
					fail(p, "a key expected");
					json_free(v);
					return NULL;
				}
				size_t kl;
				k = string(p, &kl);
				ws(p);
				if (p->i >= p->n || p->s[p->i] != ':') {
					free(k);
					fail(p, "a colon expected");
					json_free(v);
					return NULL;
				}
				p->i++;
			}
			jv *x = value(p);
			if (x == NULL) {
				free(k);
				json_free(v);
				return NULL;
			}
			v->items = xrealloc(v->items, (v->n + 1) * sizeof *v->items);
			v->items[v->n] = x;
			if (obj) {
				v->keys = xrealloc(v->keys, (v->n + 1) * sizeof *v->keys);
				v->keys[v->n] = k;
			}
			v->n++;
			ws(p);
			if (p->i < p->n && p->s[p->i] == ',') {
				p->i++;
				continue;
			}
			if (p->i < p->n && p->s[p->i] == (obj ? '}' : ']')) {
				p->i++;
				return v;
			}
			fail(p, "a comma or close expected");
			json_free(v);
			return NULL;
		}
	}
	if (c == '"') {
		jv *v = mk(J_STR);
		v->s = string(p, &v->slen);
		return v;
	}
	if (strncmp(p->s + p->i, "true", QC_MIN((size_t)4, p->n - p->i)) == 0 && p->n - p->i >= 4) {
		p->i += 4;
		jv *v = mk(J_BOOL);
		v->b = true;
		return v;
	}
	if (p->n - p->i >= 5 && strncmp(p->s + p->i, "false", 5) == 0) {
		p->i += 5;
		return mk(J_BOOL);
	}
	if (p->n - p->i >= 4 && strncmp(p->s + p->i, "null", 4) == 0) {
		p->i += 4;
		return mk(J_NULL);
	}
	if (c == '-' || (c >= '0' && c <= '9')) {
		char buf[64];
		size_t k = 0;
		while (p->i < p->n && k < sizeof buf - 1 && strchr("+-.eE0123456789", p->s[p->i]) != NULL)
			buf[k++] = p->s[p->i++];
		buf[k] = 0;
		jv *v = mk(J_NUM);
		v->num = strtod(buf, NULL);
		return v;
	}
	fail(p, "an unexpected character");
	return NULL;
}

jv *json_parse(const char *s, size_t n, char **err)
{
	parser p = {s, n, 0, NULL};
	jv *v = value(&p);
	ws(&p);
	if (v != NULL && p.i != n) {
		fail(&p, "trailing bytes");
		json_free(v);
		v = NULL;
	}
	if (err)
		*err = p.err;
	else
		free(p.err);
	return v;
}

void json_free(jv *v)
{
	if (v == NULL)
		return;
	for (size_t i = 0; i < v->n; i++) {
		json_free(v->items[i]);
		if (v->keys)
			free(v->keys[i]);
	}
	free(v->items);
	free(v->keys);
	free(v->s);
	free(v);
}

jv *json_get(const jv *o, const char *key)
{
	if (o == NULL || o->t != J_OBJ)
		return NULL;
	for (size_t i = 0; i < o->n; i++)
		if (strcmp(o->keys[i], key) == 0)
			return o->items[i];
	return NULL;
}

void json_del(jv *o, const char *key)
{
	if (o == NULL || o->t != J_OBJ)
		return;
	for (size_t i = 0; i < o->n; i++)
		if (strcmp(o->keys[i], key) == 0) {
			json_free(o->items[i]);
			free(o->keys[i]);
			memmove(o->items + i, o->items + i + 1, (o->n - i - 1) * sizeof *o->items);
			memmove(o->keys + i, o->keys + i + 1, (o->n - i - 1) * sizeof *o->keys);
			o->n--;
			return;
		}
}

bool json_equal(const jv *a, const jv *b)
{
	if (a == NULL || b == NULL)
		return a == b;
	if (a->t != b->t)
		return false;
	switch (a->t) {
	case J_NULL:
		return true;
	case J_BOOL:
		return a->b == b->b;
	case J_NUM:
		return a->num == b->num;
	case J_STR:
		return a->slen == b->slen && memcmp(a->s, b->s, a->slen) == 0;
	case J_ARR:
		if (a->n != b->n)
			return false;
		for (size_t i = 0; i < a->n; i++)
			if (!json_equal(a->items[i], b->items[i]))
				return false;
		return true;
	case J_OBJ:
		if (a->n != b->n)
			return false;
		for (size_t i = 0; i < a->n; i++)
			if (!json_equal(a->items[i], json_get(b, a->keys[i])))
				return false;
		return true;
	}
	return false;
}

double jnum(const jv *o, const char *key)
{
	jv *v = json_get(o, key);
	return v != NULL && v->t == J_NUM ? v->num : NAN;
}

const char *jstr(const jv *o, const char *key)
{
	jv *v = json_get(o, key);
	return v != NULL && v->t == J_STR ? v->s : NULL;
}

bool jis_null(const jv *o, const char *key)
{
	jv *v = json_get(o, key);
	return v != NULL && v->t == J_NULL;
}

bool jis_true(const jv *o, const char *key)
{
	jv *v = json_get(o, key);
	return v != NULL && v->t == J_BOOL && v->b;
}

bool jis_false(const jv *o, const char *key)
{
	jv *v = json_get(o, key);
	return v != NULL && v->t == J_BOOL && !v->b;
}
