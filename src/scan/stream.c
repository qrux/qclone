/* stream.c: a file's bytes, in order, through its chunkers (5.8), and what
 * a finished file adds to the index (5.11.8).
 *
 * v8: chunking is Chk-PHTE (qachunk) under the run's key, and each chunk is
 * named inline: its cutter feeds a BLAKE3 hasher the same bytes the chunker
 * scans, as they arrive, and finalizes the name at the cut. There is no hash
 * pool, so a stream never keeps a chunk's bytes, and a reader's buffer is
 * free as soon as the stream has fed it. Only bytes read ahead of a gap wait
 * in the hold (copied), until the gap is filled. */
#include "scan/internal.h"

#include <time.h>

/* held is bytes read ahead of the cursor, waiting for the gap before them. */
struct scan_held {
	scan_held *next;
	int64_t off;
	size_t n;
	uint8_t b[];
};

static void cutter_init(scan_cutter *ct, const qac_key *k, const qac_params *p)
{
	memset(ct, 0, sizeof *ct);
	qac_chunker_init(&ct->c, k, p);
	blake3_hasher_init(&ct->h);
}

scan_stream *stream_new(scan *s, scan_file *f)
{
	scan_stream *st = xcalloc(1, sizeof *st);
	st->s = s;
	st->f = f;
	pthread_mutex_init(&st->mu, NULL);
	switch (s->opt.mode) {
	case SCAN_FULL:
		st->ncuts = 1;
		st->cuts = xcalloc(1, sizeof *st->cuts);
		cutter_init(&st->cuts[0], s->key, &s->params);
		break;
	case SCAN_STUDY: {
		const scan_candidate *c = scan_candidates();
		st->ncuts = SCAN_CANDIDATES;
		st->cuts = xcalloc(SCAN_CANDIDATES, sizeof *st->cuts);
		for (int i = 0; i < SCAN_CANDIDATES; i++)
			cutter_init(&st->cuts[i], s->key, &c[i].p);
		break;
	}
	case SCAN_FILES_ONLY:
		st->whole = xmalloc(sizeof *st->whole);
		blake3_hasher_init(st->whole);
		break;
	case SCAN_RECORD:
		/* The hash time is the system clock as the read begins (call 6): an
		 * edit during the read leaves the record stale. */
		st->hashed_at = wall_ns();
		st->rec = hashrec_stream_new(s->rk);
		break;
	}
	return st;
}

static int64_t free_held(scan_stream *st)
{
	int64_t n = 0;
	for (scan_held *h = st->held, *next; h != NULL; h = next) {
		next = h->next;
		n += (int64_t)h->n;
		free(h);
	}
	st->held = NULL;
	return n;
}

void stream_free(scan_stream *st)
{
	if (st == NULL)
		return;
	int64_t held = free_held(st);
	if (held > 0)
		scan_add_held(st->s, -held);
	for (int i = 0; i < st->ncuts; i++)
		vec_free(&st->cuts[i].chunks);
	free(st->cuts);
	free(st->whole);
	hashrec_stream_free(st->rec);
	pthread_mutex_destroy(&st->mu);
	free(st);
}

/* stream_cursor is the first byte not yet chunked. It takes no lock: the
 * dispatcher asks it for every read it considers. */
int64_t stream_cursor(scan_stream *st) { return atomic_load_explicit(&st->at, memory_order_acquire); }

/* emit ends the current chunk and names it. */
static void emit(scan_cutter *ct, int how)
{
	scan_chunk ck = {.off = ct->start, .n = (uint32_t)ct->len, .how = how};
	blake3_hasher_finalize(&ct->h, ck.name, sizeof ck.name);
	blake3_hasher_init(&ct->h);
	ct->start += ct->len;
	ct->len = 0;
	vec_push(&ct->chunks, ck);
}

static void cut(scan_cutter *ct, const uint8_t *b, size_t n)
{
	while (n > 0) {
		int how = 0;
		ptrdiff_t r = qac_next(&ct->c, b, n, &how);
		if (r < 0) {
			blake3_hasher_update(&ct->h, b, n);
			ct->len += (int64_t)n;
			return;
		}
		blake3_hasher_update(&ct->h, b, (size_t)r);
		ct->len += r;
		emit(ct, how);
		b += r;
		n -= (size_t)r;
	}
}

static void feed(scan_stream *st, const uint8_t *b, size_t n)
{
	st->cursor += (int64_t)n;
	atomic_store_explicit(&st->at, st->cursor, memory_order_release);
	if (st->whole != NULL)
		blake3_hasher_update(st->whole, b, n);
	if (st->rec != NULL)
		hashrec_stream_update(st->rec, b, n);
	for (int i = 0; i < st->ncuts; i++)
		cut(&st->cuts[i], b, n);
}

/* stream_deliver takes n bytes read at off. In order, they go through the
 * cutters now (on this thread), with any held bytes that follow, and b is
 * the caller's again when it returns; ahead of the cursor, they're copied
 * into the hold. It reports how many held bytes it freed. */
int64_t stream_deliver(scan_stream *st, int64_t off, const uint8_t *b, size_t n)
{
	pthread_mutex_lock(&st->mu);
	int64_t freed = 0;
	if (st->dead || n == 0)
		goto out;
	if (off != st->cursor) {
		if (off > st->cursor) {
			scan_held *h = xmalloc(sizeof *h + n);
			h->off = off;
			h->n = n;
			memcpy(h->b, b, n);
			scan_held **at = &st->held;
			while (*at != NULL && (*at)->off < off)
				at = &(*at)->next;
			h->next = *at;
			*at = h;
			scan_add_held(st->s, (int64_t)n);
		}
		goto out;
	}
	feed(st, b, n);
	while (st->held != NULL && st->held->off <= st->cursor) {
		scan_held *h = st->held;
		st->held = h->next;
		freed += (int64_t)h->n;
		if (h->off == st->cursor)
			feed(st, h->b, h->n);
		free(h);
	}
	if (freed > 0)
		scan_add_held(st->s, -freed);
out:
	pthread_mutex_unlock(&st->mu);
	return freed;
}

/* stream_drop forgets a file's partial state: what it held, and its
 * chunks. */
void stream_drop(scan_stream *st)
{
	pthread_mutex_lock(&st->mu);
	if (!st->dead) {
		st->dead = true;
		int64_t held = free_held(st);
		if (held > 0)
			scan_add_held(st->s, -held);
		for (int i = 0; i < st->ncuts; i++)
			vec_free(&st->cuts[i].chunks);
	}
	pthread_mutex_unlock(&st->mu);
}

/* stream_end finishes the stream at the end of the file: the last bytes are
 * a final chunk, however short, and every chunk is named. It's false when
 * bytes are missing (a short read, or the stream was dropped). */
bool stream_end(scan_stream *st)
{
	pthread_mutex_lock(&st->mu);
	bool ok = !st->dead && st->cursor == st->f->m.size;
	if (ok)
		for (int i = 0; i < st->ncuts; i++)
			if (st->cuts[i].len > 0)
				emit(&st->cuts[i], QAC_CUT_END);
	pthread_mutex_unlock(&st->mu);
	return ok;
}

static void put_le(uint8_t *b, uint64_t v, int n)
{
	for (int i = 0; i < n; i++)
		b[i] = (uint8_t)(v >> (8 * i));
}

/* scan_content_id is a file's content id from its chunks (5.10.2): the
 * first 16 bytes of BLAKE3("qclone scan content v2" || size as 8 bytes
 * little-endian || for each chunk, its length as 4 bytes little-endian ||
 * its name). Two files have the same content id when they have the same
 * bytes. In memory only. */
void scan_content_id(int64_t size, const scan_chunks *chunks, uint8_t out[16])
{
	blake3_hasher h;
	blake3_hasher_init(&h);
	static const char tag[] = "qclone scan content v2";
	blake3_hasher_update(&h, tag, sizeof tag - 1);
	uint8_t b[8];
	put_le(b, (uint64_t)size, 8);
	blake3_hasher_update(&h, b, 8);
	for (size_t i = 0; chunks != NULL && i < chunks->n; i++) {
		put_le(b, chunks->v[i].n, 4);
		blake3_hasher_update(&h, b, 4);
		blake3_hasher_update(&h, chunks->v[i].name, 32);
	}
	uint8_t full[32];
	blake3_hasher_finalize(&h, full, sizeof full);
	memcpy(out, full, 16);
}

/* scan_empty_id is an empty file's content id (set by scan_prepare). */
uint8_t scan_empty_id[16];

/* shuffle_sleep sleeps up to 3 ms, at random (the shuffle hook). */
static void shuffle_sleep(void)
{
	static _Thread_local uint64_t x;
	if (x == 0)
		x = (uint64_t)mono_ns() ^ (uint64_t)(uintptr_t)&x;
	x ^= x << 13;
	x ^= x >> 7;
	x ^= x << 17;
	sleep_ns((int64_t)(x % 3000) * NS_US);
}

/* scan_complete counts a file whose bytes all went through its stream and
 * whose after-read check passed (5.18.3): its chunks are applied to the
 * index (5.11.8), and its content id is set. */
void scan_complete(scan *s, scan_stream *st)
{
	scan_file *f = st->f;
	const scan_hooks *h = scan_hooks_of(s);
	if (h != NULL && h->shuffle)
		shuffle_sleep();
	pthread_rwlock_rdlock(&s->apply_mu);
	if (s->frozen) {
		pthread_rwlock_unlock(&s->apply_mu);
		return; /* the dup log is being written from what was counted before */
	}
	switch (s->opt.mode) {
	case SCAN_FILES_ONLY: {
		uint8_t out[32];
		blake3_hasher_finalize(st->whole, out, sizeof out);
		memcpy(f->cid, out, 16);
		break;
	}
	case SCAN_FULL: {
		scan_chunks *chunks = &st->cuts[0].chunks;
		scan_content_id(f->m.size, chunks, f->cid);
		for (size_t i = 0; i < chunks->n; i++) {
			scan_chunk *ck = &chunks->v[i];
			uint32_t other;
			int64_t other_off;
			int what = index_apply(s->idx, s, ck->name, ck->n, f->id, f->key, ck->off, &other, &other_off);
			int64_t n = ck->n;
			if (what == APPLY_TOOK) {
				scan_file *o = ft_get(s->ft, other);
				atomic_fetch_add(&o->dup_bytes, n);
				scan_file_add_run(s, o, other_off, n);
				atomic_store(&o->involved, true);
				atomic_store(&f->involved, true);
			} else if (what == APPLY_DUP) {
				atomic_fetch_add(&f->dup_bytes, n);
				scan_file_add_run(s, f, ck->off, n);
				atomic_store(&f->involved, true);
				atomic_store(&ft_get(s->ft, other)->involved, true);
			}
		}
		atomic_fetch_add(&s->c.chunks, (int64_t)chunks->n);
		atomic_fetch_add(&s->c.chunk_bytes, f->m.size);
		break;
	}
	case SCAN_STUDY:
		scan_study_file(s, f, st);
		break;
	case SCAN_RECORD:
		break; /* the record is written (scan_record_write) */
	}
	for (int i = 0; i < st->ncuts; i++)
		vec_free(&st->cuts[i].chunks);
	atomic_store(&f->state, ST_DONE);
	scan_applied(s);
	pthread_rwlock_unlock(&s->apply_mu);
	scan_check_memory(s);
}

/* scan_applied counts one more file whose content is known, and runs the
 * test hook once that many are. */
void scan_applied(scan *s)
{
	int64_t n = atomic_fetch_add(&s->c.applied, 1) + 1;
	const scan_hooks *h = scan_hooks_of(s);
	bool no = false;
	if (h != NULL && h->after_files > 0 && n >= h->after_files && h->pause != NULL &&
	    atomic_compare_exchange_strong(&s->hooked, &no, true))
		h->pause(s, h->ctx);
}

uint64_t scan_key_of(scan *s, uint32_t id) { return ft_get(s->ft, id)->key; }

static int by_off(const void *a, const void *b)
{
	const scan_span *x = a, *y = b;
	return x->off < y->off ? -1 : x->off > y->off;
}

/* scan_merge_runs sorts a file's duplicate runs and joins adjacent ones, in
 * place, once, before the clone check (5.10.11). */
void scan_merge_runs(scan_spans *rs)
{
	if (rs->n > 1)
		qsort(rs->v, rs->n, sizeof *rs->v, by_off);
	size_t out = 0;
	for (size_t i = 0; i < rs->n; i++) {
		scan_span r = rs->v[i];
		if (out > 0 && rs->v[out - 1].off + rs->v[out - 1].n >= r.off) {
			int64_t end = r.off + r.n;
			if (end > rs->v[out - 1].off + rs->v[out - 1].n)
				rs->v[out - 1].n = end - rs->v[out - 1].off;
			continue;
		}
		rs->v[out++] = r;
	}
	rs->n = out;
}
