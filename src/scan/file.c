/* file.c: a file's record, a disk group's state, extensions and size
 * buckets, and the small fixed-key tables the scan keeps. */
#include "scan/internal.h"

/* --- the fixed-key table --------------------------------------------------- */

void kmap_init(scan_kmap *m) { memset(m, 0, sizeof *m); }

static size_t kslot(const scan_kmap *m, const uint8_t key[24])
{
	size_t mask = m->cap - 1;
	size_t i = (size_t)hash_bytes(key, 24) & mask;
	while (m->vals[i] != NULL && memcmp(m->keys[i], key, 24) != 0)
		i = (i + 1) & mask;
	return i;
}

void *kmap_get(const scan_kmap *m, const uint8_t key[24])
{
	if (m->cap == 0)
		return NULL;
	return m->vals[kslot(m, key)];
}

void kmap_put(scan_kmap *m, const uint8_t key[24], void *val)
{
	if ((m->n + 1) * 2 > m->cap) {
		scan_kmap old = *m;
		m->cap = old.cap ? old.cap * 2 : 64;
		m->keys = xcalloc(m->cap, sizeof *m->keys);
		m->vals = xcalloc(m->cap, sizeof *m->vals);
		m->n = 0;
		for (size_t i = 0; i < old.cap; i++)
			if (old.vals[i] != NULL) {
				size_t k = kslot(m, old.keys[i]);
				memcpy(m->keys[k], old.keys[i], 24);
				m->vals[k] = old.vals[i];
				m->n++;
			}
		free(old.keys);
		free(old.vals);
	}
	size_t i = kslot(m, key);
	if (m->vals[i] == NULL) {
		memcpy(m->keys[i], key, 24);
		m->n++;
	}
	m->vals[i] = val;
}

void kmap_free(scan_kmap *m)
{
	free(m->keys);
	free(m->vals);
	memset(m, 0, sizeof *m);
}

/* --- a file's duplicate runs ------------------------------------------------- */

/* scan_file_add_run keeps one duplicate run of f, on a file system that can
 * clone (only there does the clone check need them). */
void scan_file_add_run(scan *s, scan_file *f, int64_t off, int64_t n)
{
	if (!f->clone)
		return;
	pthread_mutex_t *l = &s->run_locks[(f->key * 0x9E3779B97F4A7C15ULL) >> 56];
	pthread_mutex_lock(l);
	vec_push(&f->runs, ((scan_span){off, n}));
	pthread_mutex_unlock(l);
	atomic_fetch_add(&s->runs_added, 1);
}

/* --- a disk group's problem state --------------------------------------------- */

void scan_group_trouble(scan_group *g, const char *why)
{
	pthread_mutex_lock(&g->problem_mu);
	if (g->problem == NULL)
		g->problem = xstrdup(why);
	pthread_mutex_unlock(&g->problem_mu);
}

char *scan_group_problem(scan_group *g)
{
	pthread_mutex_lock(&g->problem_mu);
	char *p = xstrdup(g->problem ? g->problem : "");
	pthread_mutex_unlock(&g->problem_mu);
	return p;
}

/* --- extensions and sizes ------------------------------------------------------ */

/* scan_ext_of is a path's extension (5.11.2): after the last dot of its last
 * component, 1 to 12 ASCII letters, digits, _, - or +, lowercased; "(none)"
 * when there's no dot, it's the first byte, or nothing follows it;
 * "(other)" for anything else. Written into out, which it returns. */
const char *scan_ext_of(const char *name, char out[16])
{
	const char *dot = strrchr(name, '.');
	size_t len = strlen(name);
	if (dot == NULL || dot == name || (size_t)(dot - name) == len - 1) {
		snprintf(out, 16, "(none)");
		return out;
	}
	const char *e = dot + 1;
	size_t n = strlen(e);
	if (n > 12) {
		snprintf(out, 16, "(other)");
		return out;
	}
	for (size_t k = 0; k < n; k++) {
		char c = e[k];
		if (c >= 'A' && c <= 'Z') {
			out[k] = (char)(c + 'a' - 'A');
		} else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '+') {
			out[k] = c;
		} else {
			snprintf(out, 16, "(other)");
			return out;
		}
	}
	out[n] = 0;
	return out;
}

/* The size buckets (5.11.3). */
const char *const scan_bucket_names[SCAN_BUCKETS] = {"0",          "1B-4KiB",      "4KiB-64KiB",  "64KiB-1MiB",
                                                     "1MiB-16MiB", "16MiB-256MiB", "256MiB-4GiB", "4GiB+"};

int scan_bucket_of(int64_t size)
{
	if (size == 0)
		return 0;
	if (size < 4LL << 10)
		return 1;
	if (size < 64LL << 10)
		return 2;
	if (size < 1LL << 20)
		return 3;
	if (size < 16LL << 20)
		return 4;
	if (size < 256LL << 20)
		return 5;
	if (size < 4LL << 30)
		return 6;
	return 7;
}
