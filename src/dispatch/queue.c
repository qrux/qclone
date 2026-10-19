/* queue.c: the gate the workers pass, the queue between the walk and the
 * dispatcher, and aligned read buffers. See dispatch.h. */
#include "dispatch/internal.h"

/* --- the gate ---------------------------------------------------------- */

void dispatch_gate_init(dispatch_gate *g, int limit)
{
	pthread_mutex_init(&g->mu, NULL);
	pthread_cond_init(&g->cond, NULL);
	g->limit = limit;
	g->inflight = 0;
	g->open = false;
}

void dispatch_gate_destroy(dispatch_gate *g)
{
	pthread_mutex_destroy(&g->mu);
	pthread_cond_destroy(&g->cond);
}

void dispatch_gate_acquire(dispatch_gate *g)
{
	pthread_mutex_lock(&g->mu);
	while (!g->open && g->inflight >= g->limit)
		pthread_cond_wait(&g->cond, &g->mu);
	g->inflight++;
	pthread_mutex_unlock(&g->mu);
}

void dispatch_gate_release(dispatch_gate *g)
{
	pthread_mutex_lock(&g->mu);
	g->inflight--;
	pthread_mutex_unlock(&g->mu);
	pthread_cond_signal(&g->cond);
}

void dispatch_gate_set_limit(dispatch_gate *g, int n)
{
	pthread_mutex_lock(&g->mu);
	bool changed = n != g->limit;
	g->limit = n;
	pthread_mutex_unlock(&g->mu);
	if (changed)
		pthread_cond_broadcast(&g->cond);
}

/* open_all lets everyone through, so workers can drain the queue on cancel. */
void dispatch_gate_open_all(dispatch_gate *g)
{
	pthread_mutex_lock(&g->mu);
	g->open = true;
	pthread_mutex_unlock(&g->mu);
	pthread_cond_broadcast(&g->cond);
}

/* --- the queue --------------------------------------------------------- */

/* windowPatience is how long the queue waits for the walk to fill its window
 * before handing out a file from a partial one. */
#define WINDOW_PATIENCE (500 * NS_MS)

void dispatch_queue_init(dispatch_queue *q, int window)
{
	memset(q, 0, sizeof *q);
	pthread_mutex_init(&q->mu, NULL);
	pthread_cond_init(&q->kick_c, NULL);
	q->window = window < 1 ? 1 : window;
}

void dispatch_queue_destroy(dispatch_queue *q)
{
	pthread_mutex_destroy(&q->mu);
	pthread_cond_destroy(&q->kick_c);
	vec_free(&q->fifo);
	vec_free(&q->win);
}

dispatch_queue *dispatch_queue_new(int window)
{
	dispatch_queue *q = xmalloc(sizeof *q);
	dispatch_queue_init(q, window);
	return q;
}

void dispatch_queue_free(dispatch_queue *q)
{
	if (q == NULL)
		return;
	dispatch_queue_destroy(q);
	free(q);
}

/* nudge is called with q->mu held. */
static void nudge(dispatch_queue *q)
{
	q->kick = true;
	pthread_cond_broadcast(&q->kick_c);
	if (q->notify)
		q->notify(q->notify_ctx);
}

void dispatch_queue_push(dispatch_queue *q, dispatch_file *f)
{
	pthread_mutex_lock(&q->mu);
	vec_push(&q->fifo, f);
	q->last_push = mono_ns();
	nudge(q);
	pthread_mutex_unlock(&q->mu);
}

void dispatch_queue_close(dispatch_queue *q)
{
	pthread_mutex_lock(&q->mu);
	q->closed = true;
	nudge(q);
	pthread_mutex_unlock(&q->mu);
}

bool dispatch_queue_wait_kick(dispatch_queue *q, int64_t ns)
{
	int64_t until = mono_ns() + ns;
	pthread_mutex_lock(&q->mu);
	while (!q->kick) {
		int64_t left = until - mono_ns();
		if (left <= 0)
			break;
		cond_wait_ns(&q->kick_c, &q->mu, left);
	}
	bool got = q->kick;
	q->kick = false;
	pthread_mutex_unlock(&q->mu);
	return got;
}

/* The window's heap: the lowest key first, then the lowest seq. */
static bool less(const dispatch_file *a, const dispatch_file *b)
{
	if (a->key != b->key)
		return a->key < b->key;
	return a->seq < b->seq;
}

static void heap_push(file_vec *h, dispatch_file *f)
{
	vec_push(h, f);
	size_t i = h->n - 1;
	while (i > 0) {
		size_t p = (i - 1) / 2;
		if (!less(h->v[i], h->v[p]))
			break;
		dispatch_file *t = h->v[i];
		h->v[i] = h->v[p];
		h->v[p] = t;
		i = p;
	}
}

static dispatch_file *heap_pop(file_vec *h)
{
	dispatch_file *top = h->v[0];
	h->v[0] = h->v[--h->n];
	size_t i = 0;
	for (;;) {
		size_t l = 2 * i + 1, r = l + 1, m = i;
		if (l < h->n && less(h->v[l], h->v[m]))
			m = l;
		if (r < h->n && less(h->v[r], h->v[m]))
			m = r;
		if (m == i)
			break;
		dispatch_file *t = h->v[i];
		h->v[i] = h->v[m];
		h->v[m] = t;
		i = m;
	}
	return top;
}

dispatch_file *dispatch_queue_try_pop(dispatch_queue *q, int64_t now, bool *done)
{
	pthread_mutex_lock(&q->mu);
	while (q->win.n < (size_t)q->window && q->head < q->fifo.n) {
		heap_push(&q->win, q->fifo.v[q->head]);
		q->fifo.v[q->head] = NULL;
		q->head++;
	}
	if (q->head > 4096 && q->head * 2 > q->fifo.n) {
		memmove(q->fifo.v, q->fifo.v + q->head, (q->fifo.n - q->head) * sizeof *q->fifo.v);
		q->fifo.n -= q->head;
		q->head = 0;
	}
	dispatch_file *f = NULL;
	bool d = false;
	if (q->win.n == 0)
		d = q->closed && q->head == q->fifo.n;
	else if (!(q->win.n < (size_t)q->window && !q->closed && now - q->last_push < WINDOW_PATIENCE))
		f = heap_pop(&q->win);
	pthread_mutex_unlock(&q->mu);
	if (done)
		*done = d;
	return f;
}

/* --- aligned buffers --------------------------------------------------- */

void *dispatch_aligned_buf(dispatch_buf *b, size_t n)
{
	const size_t align = 16 << 10;
	if (b->cap < n) {
		size_t size = 1 << 16;
		while (size < n)
			size <<= 1;
		free(b->p);
		void *p = NULL;
		if (posix_memalign(&p, align, size) != 0 || p == NULL)
			qc_fatal("out of memory (%zu bytes)", size);
		b->p = p;
		b->cap = size;
	}
	return b->p;
}

void dispatch_buf_free(dispatch_buf *b)
{
	free(b->p);
	b->p = NULL;
	b->cap = 0;
}
