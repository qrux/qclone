/* study.c: the mask study (spec qclone-v7.3 5.21): six chunker
 * configurations measured over every byte at once, and the rule that would
 * pick another one. v8: the candidates are Chk-PHTE's (qachunk), with the
 * masks FastCDC's study tested, applied to the AES output word; one key for
 * all six (the scan's own); min and max as before, the normal size Borg's
 * formula for each normalization level. */
#include "scan/internal.h"

#include <math.h>

#define STUDY_MIN 16384
#define STUDY_MAX 262144
#define NORMAL_NC2 49152 /* 2^16 - 2^14 */
#define NORMAL_NC1 32768 /* 2^16 - 2^15 */

static scan_candidate cands[SCAN_CANDIDATES];

static qac_params params(uint64_t mask_s, uint64_t mask_l, uint32_t normal)
{
	return (qac_params){.min = STUDY_MIN, .normal = normal, .max = STUDY_MAX, .mask_s = mask_s, .mask_l = mask_l};
}

static void make_candidates(void)
{
	/* In the study's fixed order (5.21.4): the scan's own first. */
	cands[0] = (scan_candidate){"low-nc2", qac_params_default()};
	cands[1] = (scan_candidate){"spread-nc2", params(0x2525252525250000ULL, 0x1224491224490000ULL, NORMAL_NC2)};
	cands[2] = (scan_candidate){"spread-nc1", params(0x2492924949250000ULL, 0x1249124912490000ULL, NORMAL_NC1)};
	cands[3] = (scan_candidate){"high-nc2", params(0xffffc00000000000ULL, 0xfffc000000000000ULL, NORMAL_NC2)};
	cands[4] = (scan_candidate){"high-nc1", params(0xffff800000000000ULL, 0xfffe000000000000ULL, NORMAL_NC1)};
	cands[5] = (scan_candidate){"low-nc1", params(0x000000000001ffffULL, 0x0000000000007fffULL, NORMAL_NC1)};
}

const scan_candidate *scan_candidates(void)
{
	static pthread_once_t once = PTHREAD_ONCE_INIT;
	pthread_once(&once, make_candidates);
	return cands;
}

void scan_init_study(scan *s)
{
	scan_candidates();
	for (int i = 0; i < SCAN_CANDIDATES; i++) {
		s->study_idx[i] = index_new();
		pthread_mutex_init(&s->study[i].mu, NULL);
	}
	s->whole = xcalloc(1, sizeof *s->whole);
	pthread_mutex_init(&s->whole->mu, NULL);
	kmap_init(&s->whole->seen);
	s->studying = true;
}

void scan_free_study(scan *s)
{
	if (!s->studying)
		return;
	for (int i = 0; i < SCAN_CANDIDATES; i++) {
		index_free(s->study_idx[i]);
		s->study_idx[i] = NULL;
		pthread_mutex_destroy(&s->study[i].mu);
	}
	kmap_free(&s->whole->seen);
	pthread_mutex_destroy(&s->whole->mu);
	free(s->whole);
	s->whole = NULL;
	s->studying = false;
}

/* scan_study_file counts one file for every candidate. */
void scan_study_file(scan *s, scan_file *f, scan_stream *st)
{
	for (int k = 0; k < st->ncuts; k++) {
		scan_cutter *ct = &st->cuts[k];
		scan_study_count *c = &s->study[k];
		scan_index *x = s->study_idx[k];
		int64_t lens[6] = {0};
		double sum = 0, sum_sq = 0;
		int64_t cut_n = 0;
		for (size_t i = 0; i < ct->chunks.n; i++) {
			scan_chunk *ck = &ct->chunks.v[i];
			index_add(x, ck->name, ck->n);
			int64_t n = ck->n;
			if (ck->how == QAC_CUT_END) {
				lens[0]++;
				continue;
			}
			if (ck->how == QAC_CUT_MAX)
				lens[5]++;
			else if (n < 32 << 10)
				lens[1]++;
			else if (n < 64 << 10)
				lens[2]++;
			else if (n < 128 << 10)
				lens[3]++;
			else
				lens[4]++;
			cut_n++;
			sum += (double)n;
			sum_sq += (double)n * (double)n;
		}
		pthread_mutex_lock(&c->mu);
		c->chunks += (int64_t)ct->chunks.n;
		c->bytes += f->m.size;
		for (int i = 0; i < 6; i++)
			c->lengths[i] += lens[i];
		c->sum += sum;
		c->sum_sq += sum_sq;
		c->cut_n += cut_n;
		pthread_mutex_unlock(&c->mu);
	}
	/* The whole-file distinct bytes: each distinct content once, by the
	 * scan's own candidate's content id. */
	uint8_t key[24];
	scan_content_id(f->m.size, &st->cuts[0].chunks, key);
	for (int i = 0; i < 8; i++)
		key[16 + i] = (uint8_t)((uint64_t)f->m.size >> (8 * i));
	scan_study_whole *w = s->whole;
	pthread_mutex_lock(&w->mu);
	if (kmap_get(&w->seen, key) == NULL) {
		kmap_put(&w->seen, key, (void *)1);
		w->distinct += f->m.size;
	}
	w->files++;
	w->bytes += f->m.size;
	w->sizes[scan_bucket_of(f->m.size)]++;
	pthread_mutex_unlock(&w->mu);
}

/* scan_study_empty counts an empty file (it has no chunks, and isn't
 * read). */
void scan_study_empty(scan *s)
{
	scan_study_whole *w = s->whole;
	pthread_mutex_lock(&w->mu);
	w->files++;
	w->sizes[0]++;
	pthread_mutex_unlock(&w->mu);
}

/* study_numbers is one candidate's result. */
typedef struct {
	const char *name;
	uint64_t mask_s, mask_l;
	int64_t chunks, distinct, distinct_bytes;
	int64_t dup_bytes, object_bytes, mean, sd;
	int64_t lengths[6];
} study_numbers;

typedef struct {
	int64_t distinct, bytes;
} distinct_sum;

static void sum_entry(const scan_entry *e, void *arg)
{
	distinct_sum *d = arg;
	d->distinct++;
	d->bytes += e->n;
}

static void numbers(scan *s, study_numbers out[SCAN_CANDIDATES])
{
	const scan_candidate *cs = scan_candidates();
	for (int k = 0; k < SCAN_CANDIDATES; k++) {
		scan_study_count *sc = &s->study[k];
		distinct_sum d = {0};
		index_each(s->study_idx[k], sum_entry, &d);
		pthread_mutex_lock(&sc->mu);
		study_numbers n = {.name = cs[k].name,
		                   .mask_s = cs[k].p.mask_s,
		                   .mask_l = cs[k].p.mask_l,
		                   .chunks = sc->chunks,
		                   .distinct = d.distinct,
		                   .distinct_bytes = d.bytes,
		                   .dup_bytes = sc->bytes - d.bytes,
		                   .object_bytes = d.bytes + SCAN_FRAME_OVERHEAD * d.distinct};
		memcpy(n.lengths, sc->lengths, sizeof n.lengths);
		if (sc->chunks > 0)
			n.mean = (int64_t)round((double)sc->bytes / (double)sc->chunks);
		if (sc->cut_n > 0) {
			double m = sc->sum / (double)sc->cut_n;
			n.sd = (int64_t)round(sqrt(fmax(0, sc->sum_sq / (double)sc->cut_n - m * m)));
		}
		pthread_mutex_unlock(&sc->mu);
		out[k] = n;
	}
}

int scan_winner(const int64_t *objects, size_t ndata, size_t ncand, const int64_t *bytes)
{
	if (ndata == 0)
		return 0;
	size_t best = 0;
	double best_mean = INFINITY;
	for (size_t c = 0; c < ncand; c++) {
		double m = 0;
		for (size_t d = 0; d < ndata; d++)
			m += (double)objects[d * ncand + c] / (double)QC_MAX(objects[d * ncand], (int64_t)1);
		m /= (double)ndata;
		if (m < best_mean) {
			best = c;
			best_mean = m;
		}
	}
	if (best == 0)
		return 0;
	int64_t saved = 0, total = 0;
	for (size_t d = 0; d < ndata; d++) {
		if (objects[d * ncand + best] > objects[d * ncand])
			return 0; /* worse on some data set */
		saved += objects[d * ncand] - objects[d * ncand + best];
		total += bytes[d];
	}
	if ((double)saved < 0.001 * (double)total)
		return 0;
	return (int)best;
}

/* numbers_only_fs is plan_fstype's name, or unknown: a short lowercase
 * word, never anything that names a volume. */
static const char *numbers_only_fs(const char *t)
{
	if (t[0] == 0)
		return "unknown";
	for (const char *c = t; *c; c++)
		if (!((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9')))
			return "unknown";
	return t;
}

static void addf(strvec *l, const char *fmt, ...) QC_PRINTF(2, 3);
static void addf(strvec *l, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	char *s = xvasprintf(fmt, ap);
	va_end(ap);
	vec_push(l, s);
}

/* scan_study_block is the study's report (5.21.7): ASCII, one record per
 * line, numbers only: no path, no name, no extension, no volume, no mount
 * point, no time of day, no device name, no hash. v8: the chunker line names
 * Chk-PHTE, its universal hash, and the normal sizes. */
strvec scan_study_block(scan *s, int64_t seconds)
{
	const char *status = "complete";
	switch (scan_stopped(s)) {
	case STOP_INTERRUPT:
		status = "partial interrupted";
		break;
	case STOP_MEMORY:
		status = "partial memory";
		break;
	}
	scan_study_whole *w = s->whole;
	strvec l = {0};
	addf(&l, "--- qclone mask study 2 ---");
	addf(&l, "version %s", s->opt.version);
	addf(&l, "status %s", status);
	addf(&l, "chunker chk-phte %s min %d max %d normal nc2 %d nc1 %d", qac_hash_name(s->hash), STUDY_MIN, STUDY_MAX,
	     NORMAL_NC2, NORMAL_NC1);
	addf(&l, "roots %zu", s->roots.n);
	for (size_t i = 0; i < s->roots.n; i++) {
		scan_root *r = s->roots.v[i];
		addf(&l, "root %d fs %s profile %s atime %s", r->n, numbers_only_fs(r->vol.type), r->group->hdd ? "hdd" : "ssd",
		     r->atime);
	}
	pthread_mutex_lock(&w->mu);
	addf(&l, "files %lld", (long long)w->files);
	addf(&l, "bytes %lld", (long long)w->bytes);
	addf(&l, "not_read dataless %lld unreadable %lld changed %lld", (long long)atomic_load(&s->c.dataless),
	     (long long)atomic_load(&s->c.unreadable), (long long)atomic_load(&s->c.changed));
	sbuf sizes = {0};
	for (int i = 0; i < SCAN_BUCKETS; i++)
		sb_printf(&sizes, "%s%s %lld", i ? " " : "", scan_bucket_names[i], (long long)w->sizes[i]);
	addf(&l, "sizes %s", sizes.s);
	sb_free(&sizes);
	addf(&l, "wholefile distinct_bytes %lld", (long long)w->distinct);
	int64_t wbytes = w->bytes;
	pthread_mutex_unlock(&w->mu);
	study_numbers nums[SCAN_CANDIDATES];
	numbers(s, nums);
	for (int i = 0; i < SCAN_CANDIDATES; i++) {
		study_numbers *n = &nums[i];
		addf(&l,
		     "candidate %s mask_s 0x%016llx mask_l 0x%016llx chunks %lld distinct %lld distinct_bytes %lld dup_bytes "
		     "%lld object_bytes %lld mean %lld sd %lld",
		     n->name, (unsigned long long)n->mask_s, (unsigned long long)n->mask_l, (long long)n->chunks,
		     (long long)n->distinct, (long long)n->distinct_bytes, (long long)n->dup_bytes, (long long)n->object_bytes,
		     (long long)n->mean, (long long)n->sd);
		addf(&l, "lengths %s tail %lld 16K-32K %lld 32K-64K %lld 64K-128K %lld 128K-256K %lld 256K %lld", n->name,
		     (long long)n->lengths[0], (long long)n->lengths[1], (long long)n->lengths[2], (long long)n->lengths[3],
		     (long long)n->lengths[4], (long long)n->lengths[5]);
	}
	int order[SCAN_CANDIDATES];
	for (int i = 0; i < SCAN_CANDIDATES; i++)
		order[i] = i;
	for (int i = 1; i < SCAN_CANDIDATES; i++) /* stable: ties keep the candidates' order */
		for (int k = i; k > 0 && nums[order[k]].object_bytes < nums[order[k - 1]].object_bytes; k--) {
			int t = order[k];
			order[k] = order[k - 1];
			order[k - 1] = t;
		}
	for (int rank = 0; rank < SCAN_CANDIDATES; rank++) {
		int i = order[rank];
		addf(&l, "rank %d %s object_bytes %lld vs_default %lld", rank + 1, nums[i].name,
		     (long long)nums[i].object_bytes, (long long)(nums[i].object_bytes - nums[0].object_bytes));
	}
	char verdict[64] = "none partial";
	if (strcmp(status, "complete") == 0) {
		int64_t objs[SCAN_CANDIDATES];
		for (int i = 0; i < SCAN_CANDIDATES; i++)
			objs[i] = nums[i].object_bytes;
		int wi = scan_winner(objs, 1, SCAN_CANDIDATES, &wbytes);
		if (wi == 0)
			snprintf(verdict, sizeof verdict, "default stays");
		else
			snprintf(verdict, sizeof verdict, "switch to %s", nums[wi].name);
	}
	addf(&l, "verdict %s", verdict);
	addf(&l, "time seconds %lld bound %s", (long long)seconds, scan_cpu_bound_now(s) ? "cpu" : "disk");
	addf(&l, "--- end %zu lines ---", l.n + 1);
	return l;
}
