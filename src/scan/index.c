/* index.c: the chunk index and the file table (5.13.1, 5.6.3). */
#include "scan/internal.h"

scan_index *index_new(void)
{
	scan_index *x = xcalloc(1, sizeof *x);
	for (int i = 0; i < 256; i++) {
		pthread_mutex_init(&x->shards[i].mu, NULL);
		x->shards[i].slots = xcalloc(16, sizeof(scan_entry));
		x->shards[i].cap = 16;
	}
	atomic_store(&x->bytes, 256 * 16 * SCAN_ENTRY_SIZE);
	return x;
}

void index_free(scan_index *x)
{
	if (x == NULL)
		return;
	for (int i = 0; i < 256; i++) {
		pthread_mutex_destroy(&x->shards[i].mu);
		free(x->shards[i].slots);
	}
	free(x);
}

static uint64_t le64(const uint8_t *b)
{
	uint64_t v = 0;
	for (int i = 7; i >= 0; i--)
		v = v << 8 | b[i];
	return v;
}

/* find returns the slot for name: its entry, or the empty slot it would go
 * in. The caller holds the shard's lock. */
static scan_entry *find(scan_shard *sh, const uint8_t name[16])
{
	uint64_t mask = sh->cap - 1;
	uint64_t i = le64(name + 8) & mask;
	for (;;) {
		scan_entry *e = &sh->slots[i];
		if (e->n == 0 || memcmp(e->name, name, 16) == 0)
			return e;
		i = (i + 1) & mask;
	}
}

/* grow doubles the table once it's 75% full. */
static void grow(scan_index *x, scan_shard *sh)
{
	if ((sh->used + 1) * 4 <= sh->cap * 3)
		return;
	scan_entry *old = sh->slots;
	size_t n = sh->cap;
	sh->cap = 2 * n;
	sh->slots = xcalloc(sh->cap, sizeof(scan_entry));
	for (size_t i = 0; i < n; i++)
		if (old[i].n != 0)
			*find(sh, old[i].name) = old[i];
	free(old);
	atomic_fetch_add(&x->bytes, (int64_t)n * SCAN_ENTRY_SIZE);
}

/* index_apply puts one chunk occurrence of file id (canonical key key), at
 * offset off and length n, in the index (5.11.8), and says what it was. For
 * APPLY_TOOK, *old_owner and *old_off are the previous owner and its
 * occurrence; for APPLY_DUP, *old_owner is the owner. */
int index_apply(scan_index *x, scan *s, const uint8_t name[16], uint32_t n, uint32_t id, uint64_t key, int64_t off,
                uint32_t *old_owner, int64_t *old_off)
{
	scan_shard *sh = &x->shards[name[0]];
	pthread_mutex_lock(&sh->mu);
	scan_entry *e = find(sh, name);
	*old_owner = 0;
	*old_off = 0;
	int what;
	if (e->n == 0) {
		grow(x, sh);
		e = find(sh, name);
		memcpy(e->name, name, 16);
		e->n = n;
		e->owner = id;
		e->off = off;
		sh->used++;
		atomic_fetch_add(&x->distinct, 1);
		what = APPLY_NEW;
	} else if (e->owner != id && scan_key_of(s, e->owner) > key) {
		*old_owner = e->owner;
		*old_off = e->off;
		e->owner = id;
		e->off = off;
		what = APPLY_TOOK;
	} else {
		*old_owner = e->owner;
		what = APPLY_DUP;
	}
	pthread_mutex_unlock(&sh->mu);
	return what;
}

/* index_add puts a chunk in the index if it isn't there (the mask study
 * counts distinct chunks only). */
void index_add(scan_index *x, const uint8_t name[16], uint32_t n)
{
	scan_shard *sh = &x->shards[name[0]];
	pthread_mutex_lock(&sh->mu);
	if (find(sh, name)->n == 0) {
		grow(x, sh);
		scan_entry *e = find(sh, name);
		memset(e, 0, sizeof *e);
		memcpy(e->name, name, 16);
		e->n = n;
		sh->used++;
		atomic_fetch_add(&x->distinct, 1);
	}
	pthread_mutex_unlock(&sh->mu);
}

/* index_each calls fn for every entry; nothing may change the index
 * meanwhile. */
void index_each(scan_index *x, void (*fn)(const scan_entry *e, void *arg), void *arg)
{
	for (int i = 0; i < 256; i++) {
		scan_shard *sh = &x->shards[i];
		for (size_t k = 0; k < sh->cap; k++)
			if (sh->slots[k].n != 0)
				fn(&sh->slots[k], arg);
	}
}

/* --- the file table ------------------------------------------------------------ */

uint32_t ft_add(scan_file_table *t, scan_file *f)
{
	pthread_mutex_lock(&t->mu);
	uint32_t id = atomic_load(&t->n);
	_Atomic(scan_file *) *b = atomic_load(&t->blocks[id >> 16]);
	if (b == NULL) {
		b = xcalloc(SCAN_FT_BLOCK, sizeof *b);
		atomic_store(&t->blocks[id >> 16], b);
	}
	atomic_store(&b[id & 0xffff], f);
	atomic_store(&t->n, id + 1);
	pthread_mutex_unlock(&t->mu);
	return id;
}

scan_file *ft_get(scan_file_table *t, uint32_t id)
{
	return atomic_load(&atomic_load(&t->blocks[id >> 16])[id & 0xffff]);
}

size_t ft_len(scan_file_table *t) { return atomic_load(&t->n); }
