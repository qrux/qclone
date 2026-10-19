/* util.c: small things the engine needs that Go had built in: a string-keyed
 * map, a closed-once channel, and enough of encoding/json to read and write
 * .map files and read smartctl's output. (Go's util.go held only the float64
 * bit conversions, which are inline in internal.h.) */
#include "copier/internal.h"

/* --- cp_strmap ----------------------------------------------------------- */

static size_t sm_slot(const cp_strmap *m, const char *k, bool *found)
{
	size_t mask = m->cap - 1, i = (size_t)hash_str(k) & mask, tomb = SIZE_MAX;
	for (;;) {
		if (m->used[i] == 0) {
			*found = false;
			return tomb != SIZE_MAX ? tomb : i;
		}
		if (m->used[i] == 2) {
			if (tomb == SIZE_MAX)
				tomb = i;
		} else if (strcmp(m->keys[i], k) == 0) {
			*found = true;
			return i;
		}
		i = (i + 1) & mask;
	}
}

static void sm_rehash(cp_strmap *m, size_t cap)
{
	cp_strmap old = *m;
	m->cap = cap;
	m->n = 0;
	m->dead = 0;
	m->keys = xcalloc(cap, sizeof *m->keys);
	m->vals = xcalloc(cap, sizeof *m->vals);
	m->used = xcalloc(cap, 1);
	for (size_t i = 0; i < old.cap; i++) {
		if (old.used[i] != 1)
			continue;
		bool f;
		size_t j = sm_slot(m, old.keys[i], &f);
		m->keys[j] = old.keys[i];
		m->vals[j] = old.vals[i];
		m->used[j] = 1;
		m->n++;
	}
	for (size_t i = 0; i < old.cap; i++)
		if (old.used[i] == 2)
			free(old.keys[i]);
	free(old.keys);
	free(old.vals);
	free(old.used);
}

void *cp_strmap_get(const cp_strmap *m, const char *k, bool *found)
{
	bool f = false;
	void *v = NULL;
	if (m->cap) {
		size_t i = sm_slot(m, k, &f);
		if (f)
			v = m->vals[i];
	}
	if (found)
		*found = f;
	return v;
}

void cp_strmap_put(cp_strmap *m, const char *k, void *v)
{
	if ((m->n + m->dead + 1) * 4 >= m->cap * 3)
		sm_rehash(m, (m->n + 1) * 2 >= m->cap ? (m->cap ? m->cap * 2 : 16) : m->cap);
	bool f;
	size_t i = sm_slot(m, k, &f);
	if (!f) {
		if (m->used[i] == 2) {
			free(m->keys[i]);
			m->dead--;
		}
		m->keys[i] = xstrdup(k);
		m->used[i] = 1;
		m->n++;
	}
	m->vals[i] = v;
}

bool cp_strmap_del(cp_strmap *m, const char *k)
{
	if (!m->cap)
		return false;
	bool f;
	size_t i = sm_slot(m, k, &f);
	if (f) {
		m->used[i] = 2; /* the key stays until it's reused or the map goes */
		m->vals[i] = NULL;
		m->n--;
		m->dead++;
	}
	return f;
}

void cp_strmap_free(cp_strmap *m)
{
	for (size_t i = 0; i < m->cap; i++)
		if (m->used[i])
			free(m->keys[i]);
	free(m->keys);
	free(m->vals);
	free(m->used);
	memset(m, 0, sizeof *m);
}

/* --- cp_map --------------------------------------------------------------- */

void cp_map_init(cp_map *m) { memset(m, 0, sizeof *m); }

static size_t map_slot(const cp_map *m, uint64_t key, bool *found)
{
	size_t mask = m->cap - 1, i = (size_t)hash_u64(key) & mask, tomb = SIZE_MAX;
	for (;;) {
		if (m->used[i] == 0) {
			*found = false;
			return tomb != SIZE_MAX ? tomb : i;
		}
		if (m->used[i] == 2) {
			if (tomb == SIZE_MAX)
				tomb = i;
		} else if (m->keys[i] == key) {
			*found = true;
			return i;
		}
		i = (i + 1) & mask;
	}
}

static void map_rehash(cp_map *m, size_t cap)
{
	cp_map old = *m;
	m->cap = cap;
	m->n = m->dead = 0;
	m->keys = xcalloc(cap, sizeof *m->keys);
	m->vals = xcalloc(cap, sizeof *m->vals);
	m->used = xcalloc(cap, 1);
	for (size_t i = 0; i < old.cap; i++)
		if (old.used[i] == 1)
			cp_map_put(m, old.keys[i], old.vals[i]);
	free(old.keys);
	free(old.vals);
	free(old.used);
}

void *cp_map_get(const cp_map *m, uint64_t key, bool *found)
{
	bool f = false;
	void *v = NULL;
	if (m->cap) {
		size_t i = map_slot(m, key, &f);
		if (f)
			v = m->vals[i];
	}
	if (found)
		*found = f;
	return v;
}

void cp_map_put(cp_map *m, uint64_t key, void *val)
{
	if ((m->n + m->dead + 1) * 4 >= m->cap * 3) /* grow, or just sweep out the deleted slots */
		map_rehash(m, (m->n + 1) * 2 >= m->cap ? (m->cap ? m->cap * 2 : 16) : m->cap);
	bool f;
	size_t i = map_slot(m, key, &f);
	if (!f) {
		if (m->used[i] == 2)
			m->dead--;
		m->keys[i] = key;
		m->used[i] = 1;
		m->n++;
	}
	m->vals[i] = val;
}

bool cp_map_del(cp_map *m, uint64_t key)
{
	if (!m->cap)
		return false;
	bool f;
	size_t i = map_slot(m, key, &f);
	if (f) {
		m->used[i] = 2;
		m->vals[i] = NULL;
		m->n--;
		m->dead++;
	}
	return f;
}

void cp_map_free(cp_map *m)
{
	free(m->keys);
	free(m->vals);
	free(m->used);
	memset(m, 0, sizeof *m);
}

/* --- cp_event ------------------------------------------------------------- */

void cp_event_init(cp_event *ev)
{
	pthread_mutex_init(&ev->m, NULL);
	pthread_cond_init(&ev->c, NULL);
	ev->set = false;
}

void cp_event_set(cp_event *ev)
{
	pthread_mutex_lock(&ev->m);
	ev->set = true;
	pthread_cond_broadcast(&ev->c);
	pthread_mutex_unlock(&ev->m);
}

bool cp_event_is_set(cp_event *ev)
{
	pthread_mutex_lock(&ev->m);
	bool s = ev->set;
	pthread_mutex_unlock(&ev->m);
	return s;
}

void cp_event_wait(cp_event *ev, stoptok *stop)
{
	pthread_mutex_lock(&ev->m);
	while (!ev->set && !(stop && stop_done(stop))) {
		if (stop)
			cond_wait_ns(&ev->c, &ev->m, 5 * NS_MS); /* a stop token can't wake this cond: look again soon */
		else
			pthread_cond_wait(&ev->c, &ev->m);
	}
	pthread_mutex_unlock(&ev->m);
}

void cp_event_destroy(cp_event *ev)
{
	pthread_mutex_destroy(&ev->m);
	pthread_cond_destroy(&ev->c);
}

/* --- JSON ------------------------------------------------------------------ */

/* utf8_decode reads one rune at s (n bytes left): its length, and *r, or
 * length 1 and *r = -1 when the bytes aren't valid UTF-8 (Go's RuneError of
 * width 1). */
static size_t utf8_decode(const unsigned char *s, size_t n, int32_t *r)
{
	unsigned char c = s[0];
	if (c < 0x80) {
		*r = c;
		return 1;
	}
	int need;
	int32_t v, min;
	if (c >= 0xc2 && c <= 0xdf) {
		need = 1, v = c & 0x1f, min = 0x80;
	} else if (c >= 0xe0 && c <= 0xef) {
		need = 2, v = c & 0x0f, min = 0x800;
	} else if (c >= 0xf0 && c <= 0xf4) {
		need = 3, v = c & 0x07, min = 0x10000;
	} else {
		*r = -1;
		return 1;
	}
	if ((size_t)need >= n) {
		*r = -1;
		return 1;
	}
	for (int i = 1; i <= need; i++) {
		if ((s[i] & 0xc0) != 0x80) {
			*r = -1;
			return 1;
		}
		v = (v << 6) | (s[i] & 0x3f);
	}
	if (v < min || v > 0x10ffff || (v >= 0xd800 && v <= 0xdfff)) {
		*r = -1;
		return 1;
	}
	*r = v;
	return (size_t)need + 1;
}

static void utf8_put(sbuf *b, int32_t r)
{
	char o[4];
	size_t n;
	if (r < 0x80) {
		o[0] = (char)r, n = 1;
	} else if (r < 0x800) {
		o[0] = (char)(0xc0 | (r >> 6)), o[1] = (char)(0x80 | (r & 0x3f)), n = 2;
	} else if (r < 0x10000) {
		o[0] = (char)(0xe0 | (r >> 12)), o[1] = (char)(0x80 | ((r >> 6) & 0x3f)), o[2] = (char)(0x80 | (r & 0x3f)), n = 3;
	} else {
		o[0] = (char)(0xf0 | (r >> 18)), o[1] = (char)(0x80 | ((r >> 12) & 0x3f));
		o[2] = (char)(0x80 | ((r >> 6) & 0x3f)), o[3] = (char)(0x80 | (r & 0x3f)), n = 4;
	}
	sb_addn(b, o, n);
}

void cp_json_quote(sbuf *b, const char *s)
{
	static const char hex[] = "0123456789abcdef";
	const unsigned char *p = (const unsigned char *)s;
	size_t n = strlen(s);
	sb_addc(b, '"');
	for (size_t i = 0; i < n;) {
		unsigned char c = p[i];
		if (c < 0x80) {
			switch (c) {
			case '"': sb_add(b, "\\\""); break;
			case '\\': sb_add(b, "\\\\"); break;
			case '\b': sb_add(b, "\\b"); break;
			case '\f': sb_add(b, "\\f"); break;
			case '\n': sb_add(b, "\\n"); break;
			case '\r': sb_add(b, "\\r"); break;
			case '\t': sb_add(b, "\\t"); break;
			default:
				if (c < 0x20 || c == '<' || c == '>' || c == '&') {
					char u[7] = {'\\', 'u', '0', '0', hex[c >> 4], hex[c & 0xf], 0};
					sb_add(b, u);
				} else {
					sb_addc(b, (char)c);
				}
			}
			i++;
			continue;
		}
		int32_t r;
		size_t k = utf8_decode(p + i, n - i, &r);
		if (r < 0)
			sb_add(b, "\\ufffd");
		else if (r == 0x2028 || r == 0x2029)
			sb_add(b, r == 0x2028 ? "\\u2028" : "\\u2029");
		else
			sb_addn(b, s + i, k);
		i += k;
	}
	sb_addc(b, '"');
}

typedef struct {
	const char *s;
	size_t n, i;
	int depth;
} jparser;

static void jws(jparser *p)
{
	while (p->i < p->n && (p->s[p->i] == ' ' || p->s[p->i] == '\t' || p->s[p->i] == '\n' || p->s[p->i] == '\r'))
		p->i++;
}

static void jfree_inner(cp_json *j)
{
	free(j->s);
	for (size_t k = 0; k < j->n; k++) {
		jfree_inner(&j->items[k]);
		if (j->keys)
			free(j->keys[k]);
	}
	free(j->items);
	free(j->keys);
}

void cp_json_free(cp_json *j)
{
	if (j == NULL)
		return;
	jfree_inner(j);
	free(j);
}

static int hexval(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

static int jhex4(jparser *p, int32_t *v)
{
	if (p->i + 4 > p->n)
		return -1;
	int32_t r = 0;
	for (int k = 0; k < 4; k++) {
		int h = hexval(p->s[p->i + (size_t)k]);
		if (h < 0)
			return -1;
		r = r * 16 + h;
	}
	p->i += 4;
	*v = r;
	return 0;
}

/* jstring reads a string at p->i (on its opening quote), unescaped into *b,
 * with invalid UTF-8 as U+FFFD, as Go's decoder does. */
static int jstring(jparser *p, sbuf *b)
{
	p->i++; /* the quote */
	sb_add(b, "");
	while (p->i < p->n) {
		unsigned char c = (unsigned char)p->s[p->i];
		if (c == '"') {
			p->i++;
			return 0;
		}
		if (c < 0x20)
			return -1;
		if (c == '\\') {
			if (++p->i >= p->n)
				return -1;
			char e = p->s[p->i++];
			switch (e) {
			case '"': sb_addc(b, '"'); break;
			case '\\': sb_addc(b, '\\'); break;
			case '/': sb_addc(b, '/'); break;
			case 'b': sb_addc(b, '\b'); break;
			case 'f': sb_addc(b, '\f'); break;
			case 'n': sb_addc(b, '\n'); break;
			case 'r': sb_addc(b, '\r'); break;
			case 't': sb_addc(b, '\t'); break;
			case 'u': {
				int32_t r;
				if (jhex4(p, &r) != 0)
					return -1;
				if (r >= 0xd800 && r < 0xdc00) {
					/* a surrogate pair, or a lone half (U+FFFD) */
					int32_t lo;
					size_t save = p->i;
					if (p->i + 2 <= p->n && p->s[p->i] == '\\' && p->s[p->i + 1] == 'u') {
						p->i += 2;
						if (jhex4(p, &lo) == 0 && lo >= 0xdc00 && lo < 0xe000) {
							utf8_put(b, 0x10000 + ((r - 0xd800) << 10) + (lo - 0xdc00));
							break;
						}
					}
					p->i = save;
					utf8_put(b, 0xfffd);
				} else if (r >= 0xdc00 && r < 0xe000) {
					utf8_put(b, 0xfffd);
				} else {
					utf8_put(b, r);
				}
				break;
			}
			default:
				return -1;
			}
			continue;
		}
		int32_t r;
		size_t k = utf8_decode((const unsigned char *)p->s + p->i, p->n - p->i, &r);
		if (r < 0)
			utf8_put(b, 0xfffd);
		else
			sb_addn(b, p->s + p->i, k);
		p->i += k;
	}
	return -1;
}

static int jvalue(jparser *p, cp_json *out);

static int jnumber(jparser *p, cp_json *out)
{
	size_t st = p->i;
	if (p->i < p->n && p->s[p->i] == '-')
		p->i++;
	if (p->i >= p->n)
		return -1;
	if (p->s[p->i] == '0') {
		p->i++;
	} else if (p->s[p->i] >= '1' && p->s[p->i] <= '9') {
		while (p->i < p->n && p->s[p->i] >= '0' && p->s[p->i] <= '9')
			p->i++;
	} else {
		return -1;
	}
	if (p->i < p->n && p->s[p->i] == '.') {
		p->i++;
		size_t d = p->i;
		while (p->i < p->n && p->s[p->i] >= '0' && p->s[p->i] <= '9')
			p->i++;
		if (p->i == d)
			return -1;
	}
	if (p->i < p->n && (p->s[p->i] == 'e' || p->s[p->i] == 'E')) {
		p->i++;
		if (p->i < p->n && (p->s[p->i] == '+' || p->s[p->i] == '-'))
			p->i++;
		size_t d = p->i;
		while (p->i < p->n && p->s[p->i] >= '0' && p->s[p->i] <= '9')
			p->i++;
		if (p->i == d)
			return -1;
	}
	out->t = CP_JNUM;
	out->s = xstrndup(p->s + st, p->i - st);
	out->slen = p->i - st;
	return 0;
}

static int jlit(jparser *p, const char *w)
{
	size_t k = strlen(w);
	if (p->i + k > p->n || memcmp(p->s + p->i, w, k) != 0)
		return -1;
	p->i += k;
	return 0;
}

static int jcontainer(jparser *p, cp_json *out, bool obj)
{
	if (++p->depth > 10000) /* Go's decoder refuses deeper nesting */
		return -1;
	out->t = obj ? CP_JOBJ : CP_JARR;
	p->i++;
	size_t cap = 0;
	jws(p);
	if (p->i < p->n && p->s[p->i] == (obj ? '}' : ']')) {
		p->i++;
		p->depth--;
		return 0;
	}
	for (;;) {
		char *key = NULL;
		if (obj) {
			jws(p);
			if (p->i >= p->n || p->s[p->i] != '"')
				return -1;
			sbuf kb = {0};
			if (jstring(p, &kb) != 0) {
				sb_free(&kb);
				return -1;
			}
			key = sb_take(&kb);
			jws(p);
			if (p->i >= p->n || p->s[p->i] != ':') {
				free(key);
				return -1;
			}
			p->i++;
		}
		if (out->n == cap) {
			cap = cap ? cap * 2 : 4;
			out->items = xrealloc(out->items, cap * sizeof *out->items);
			if (obj)
				out->keys = xrealloc(out->keys, cap * sizeof *out->keys);
		}
		memset(&out->items[out->n], 0, sizeof out->items[0]);
		if (obj)
			out->keys[out->n] = key;
		out->n++;
		if (jvalue(p, &out->items[out->n - 1]) != 0)
			return -1;
		jws(p);
		if (p->i >= p->n)
			return -1;
		char c = p->s[p->i++];
		if (c == ',')
			continue;
		if (c == (obj ? '}' : ']')) {
			p->depth--;
			return 0;
		}
		return -1;
	}
}

static int jvalue(jparser *p, cp_json *out)
{
	jws(p);
	if (p->i >= p->n)
		return -1;
	switch (p->s[p->i]) {
	case '{':
		return jcontainer(p, out, true);
	case '[':
		return jcontainer(p, out, false);
	case '"': {
		sbuf b = {0};
		if (jstring(p, &b) != 0) {
			sb_free(&b);
			return -1;
		}
		out->t = CP_JSTR;
		out->slen = b.n;
		out->s = sb_take(&b);
		return 0;
	}
	case 't':
		out->t = CP_JBOOL, out->b = true;
		return jlit(p, "true");
	case 'f':
		out->t = CP_JBOOL, out->b = false;
		return jlit(p, "false");
	case 'n':
		out->t = CP_JNULL;
		return jlit(p, "null");
	default:
		return jnumber(p, out);
	}
}

cp_json *cp_json_parse(const char *s, size_t n)
{
	jparser p = {s, n, 0, 0};
	cp_json *j = xcalloc(1, sizeof *j);
	if (jvalue(&p, j) != 0) {
		cp_json_free(j);
		return NULL;
	}
	jws(&p);
	if (p.i != p.n) {
		cp_json_free(j);
		return NULL;
	}
	return j;
}

static bool ascii_fold_eq(const char *a, const char *b)
{
	for (; *a && *b; a++, b++) {
		char x = *a, y = *b;
		if (x >= 'A' && x <= 'Z')
			x = (char)(x + 32);
		if (y >= 'A' && y <= 'Z')
			y = (char)(y + 32);
		if (x != y)
			return false;
	}
	return *a == *b;
}

const cp_json *cp_json_field(const cp_json *j, const char *key)
{
	if (j == NULL || j->t != CP_JOBJ)
		return NULL;
	const cp_json *v = NULL;
	for (size_t k = 0; k < j->n; k++)
		if (ascii_fold_eq(j->keys[k], key))
			v = &j->items[k];
	return v;
}

bool cp_json_int(const cp_json *j, int64_t *out)
{
	if (j == NULL || j->t == CP_JNULL)
		return true;
	if (j->t != CP_JNUM)
		return false;
	const char *s = j->s;
	bool neg = *s == '-';
	if (neg)
		s++;
	uint64_t v = 0;
	for (; *s; s++) {
		if (*s < '0' || *s > '9')
			return false; /* a fraction or an exponent: not an int64 */
		uint64_t d = (uint64_t)(*s - '0');
		if (v > (UINT64_MAX - d) / 10)
			return false;
		v = v * 10 + d;
	}
	if (neg ? v > (uint64_t)INT64_MAX + 1 : v > (uint64_t)INT64_MAX)
		return false;
	*out = neg ? (int64_t)(0 - v) : (int64_t)v;
	return true;
}
