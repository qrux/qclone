/* duplog.c: the dup log (5.15): JSON Lines, a header, one line per content
 * with every path where it appeared, and a footer with the totals and the
 * tables. No hash of any kind is in it. */
#include "scan/internal.h"

#include <time.h>
#include <unistd.h>

/* duplogVersion is the dup log's format (5.15.5): 4 adds the partial
 * fields. */
#define DUPLOG_VERSION 4

/* chunker_name names the chunker's definition (5.15.5); it changes only
 * when the definition does. v8: Chk-PHTE under the run's key, with the
 * scan's parameters (qac_params_default: low-nc2, 16384/49152/262144). */
static const char *chunker_name(qac_hash h)
{
	return h == QAC_TOEPLITZ ? "chk-phte toeplitz low-nc2 16384/49152/262144 qclone-v8"
	                         : "chk-phte goldilocks low-nc2 16384/49152/262144 qclone-v8";
}

/* partial_note is the fixed text a partial log's header carries as its
 * second key, and the queries print first (5.15.5, Q's decision C). */
static char *partial_note(int by)
{
	const char *how = by == STOP_MEMORY ? "(at its memory budget)" : "(Ctrl-C)";
	return xasprintf("PARTIAL: this scan was stopped before it finished %s. Only files read before the stop are "
	                 "listed; every count covers only them.",
	                 how);
}

/* jw writes JSON with keys in the order given, through a 1 MiB buffer:
 * strings as Go's encoding/json writes them, with HTML escaping off, so <,
 * > and & appear as themselves. */
typedef struct {
	int fd;
	sbuf b;
	int err; /* the first write's errno (0: none) */
} jw;

static void jw_flush(jw *j)
{
	if (j->b.n > 0 && j->err == 0 && write_all(j->fd, j->b.s, j->b.n) != 0)
		j->err = errno ? errno : EIO;
	sb_reset(&j->b);
}

static void raw(jw *j, const char *s)
{
	sb_add(&j->b, s);
	if (j->b.n >= 1 << 20)
		jw_flush(j);
}

/* utf8_decode is Go's utf8.DecodeRuneInString on s[0..n): the rune and its
 * size, or (-1, 1) for a byte that doesn't start valid UTF-8. */
static int32_t utf8_decode(const unsigned char *s, size_t n, int *size)
{
	unsigned char b = s[0];
	*size = 1;
	if (b < 0x80)
		return b;
	int need;
	unsigned char lo = 0x80, hi = 0xBF;
	int32_t r;
	if (b >= 0xC2 && b <= 0xDF) {
		need = 1;
		r = b & 0x1F;
	} else if (b >= 0xE0 && b <= 0xEF) {
		need = 2;
		r = b & 0x0F;
		if (b == 0xE0)
			lo = 0xA0;
		else if (b == 0xED)
			hi = 0x9F;
	} else if (b >= 0xF0 && b <= 0xF4) {
		need = 3;
		r = b & 0x07;
		if (b == 0xF0)
			lo = 0x90;
		else if (b == 0xF4)
			hi = 0x8F;
	} else {
		return -1;
	}
	if ((size_t)need >= n)
		return -1;
	if (s[1] < lo || s[1] > hi)
		return -1;
	r = r << 6 | (s[1] & 0x3F);
	for (int i = 2; i <= need; i++) {
		if (s[i] < 0x80 || s[i] > 0xBF)
			return -1;
		r = r << 6 | (s[i] & 0x3F);
	}
	*size = need + 1;
	return r;
}

static bool utf8_valid(const char *p)
{
	const unsigned char *s = (const unsigned char *)p;
	size_t n = strlen(p);
	for (size_t i = 0; i < n;) {
		int size;
		if (utf8_decode(s + i, n - i, &size) < 0)
			return false;
		i += (size_t)size;
	}
	return true;
}

static void str(jw *j, const char *p)
{
	static const char hex[] = "0123456789abcdef";
	const unsigned char *s = (const unsigned char *)p;
	size_t n = strlen(p);
	sb_addc(&j->b, '"');
	for (size_t i = 0; i < n;) {
		unsigned char b = s[i];
		if (b < 0x80) {
			switch (b) {
			case '\\':
			case '"':
				sb_addc(&j->b, '\\');
				sb_addc(&j->b, (char)b);
				break;
			case '\b':
				sb_add(&j->b, "\\b");
				break;
			case '\f':
				sb_add(&j->b, "\\f");
				break;
			case '\n':
				sb_add(&j->b, "\\n");
				break;
			case '\r':
				sb_add(&j->b, "\\r");
				break;
			case '\t':
				sb_add(&j->b, "\\t");
				break;
			default:
				if (b < 0x20) {
					char u[7] = {'\\', 'u', '0', '0', hex[b >> 4], hex[b & 0xF], 0};
					sb_add(&j->b, u);
				} else {
					sb_addc(&j->b, (char)b);
				}
			}
			i++;
			continue;
		}
		int size;
		int32_t r = utf8_decode(s + i, n - i, &size);
		if (r < 0)
			sb_add(&j->b, "\\ufffd");
		else if (r == 0x2028 || r == 0x2029)
			sb_printf(&j->b, "\\u202%c", hex[r & 0xF]);
		else
			sb_addn(&j->b, (const char *)s + i, (size_t)size);
		i += (size_t)size;
	}
	sb_addc(&j->b, '"');
	if (j->b.n >= 1 << 20)
		jw_flush(j);
}

static void base64(sbuf *b, const unsigned char *s, size_t n)
{
	static const char tab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	for (size_t i = 0; i < n; i += 3) {
		uint32_t v = (uint32_t)s[i] << 16;
		if (i + 1 < n)
			v |= (uint32_t)s[i + 1] << 8;
		if (i + 2 < n)
			v |= s[i + 2];
		sb_addc(b, tab[v >> 18 & 63]);
		sb_addc(b, tab[v >> 12 & 63]);
		sb_addc(b, i + 1 < n ? tab[v >> 6 & 63] : '=');
		sb_addc(b, i + 2 < n ? tab[v & 63] : '=');
	}
}

/* path writes a path value (5.15.4): a JSON string when it's valid UTF-8,
 * else {"b64": its raw bytes}, since a JSON string would turn bad bytes into
 * U+FFFD and lose the path. */
static void path(jw *j, const char *p)
{
	if (utf8_valid(p)) {
		str(j, p);
		return;
	}
	raw(j, "{\"b64\":\"");
	base64(&j->b, (const unsigned char *)p, strlen(p));
	raw(j, "\"}");
}

static void key(jw *j, const char *k)
{
	sb_printf(&j->b, "\"%s\":", k);
}

static void jint(jw *j, const char *k, int64_t v)
{
	key(j, k);
	sb_printf(&j->b, "%lld", (long long)v);
}

static void jbool(jw *j, const char *k, bool v)
{
	key(j, k);
	raw(j, v ? "true" : "false");
}

static void str_or_null(jw *j, const char *k, const char *v)
{
	key(j, k);
	if (v == NULL || v[0] == 0)
		raw(j, "null");
	else
		str(j, v);
}

/* rfc3339 is Go's t.UTC().Format("2006-01-02T15:04:05Z"). */
static void rfc3339(char out[32], int64_t wall)
{
	time_t t = (time_t)(wall / NS_S);
	if (wall < 0 && wall % NS_S != 0)
		t--;
	struct tm tm;
	gmtime_r(&t, &tm);
	strftime(out, 32, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

static const char *base_name(const char *p)
{
	const char *s = strrchr(p, '/');
	return s ? s + 1 : p;
}

static void write_rows(scan *s, jw *j, const scan_rows *rows)
{
	raw(j, "[");
	for (size_t i = 0; i < rows->n; i++) {
		const scan_row *r = &rows->v[i];
		if (i > 0)
			raw(j, ",");
		raw(j, "{\"row\":");
		str(j, r->name);
		raw(j, ",");
		jint(j, "files", r->files);
		raw(j, ",");
		jint(j, "bytes", r->bytes);
		raw(j, ",");
		jint(j, "wasted_files", r->wasted_files);
		if (s->opt.mode == SCAN_FULL) {
			raw(j, ",");
			jint(j, "wasted_chunks", r->wasted_chunks);
		} else {
			raw(j, ",\"wasted_chunks\":null");
		}
		raw(j, "}");
	}
	raw(j, "]");
}

typedef struct {
	char *path;
	scan_file *f;
} pp;

static int by_path(const void *a, const void *b) { return strcmp(((const pp *)a)->path, ((const pp *)b)->path); }

/* scan_write_dup_log writes the whole log, in one sequential pass, then
 * flushes it with fsync and closes it (5.15.10). A partial log is the same
 * format, marked (5.15.12). 0, or -1 with err. */
int scan_write_dup_log(scan *s, scan_report *rep, qerr *err)
{
	scan_output *o = s->duplog;
	jw jj = {.fd = o->fd}, *j = &jj;
	const char *mode = s->opt.mode == SCAN_FILES_ONLY ? "files-only" : "full";
	char when[32];
	/* The header. */
	raw(j, "{\"t\":\"header\",");
	if (!rep->complete) {
		key(j, "note");
		char *note = partial_note(rep->stopped_by);
		str(j, note);
		free(note);
		raw(j, ",");
	}
	jbool(j, "complete", rep->complete);
	raw(j, ",");
	str_or_null(j, "stopped_by", scan_stop_word(rep->stopped_by));
	raw(j, ",");
	jint(j, "qclone_duplog", DUPLOG_VERSION);
	raw(j, ",");
	key(j, "version");
	str(j, s->opt.version);
	raw(j, ",");
	key(j, "started");
	rfc3339(when, s->opt.started);
	str(j, when);
	raw(j, ",\"roots\":[");
	for (size_t i = 0; i < s->roots.n; i++) {
		if (i > 0)
			raw(j, ",");
		path(j, s->roots.v[i]->abs);
	}
	raw(j, "],\"mode\":");
	str(j, mode);
	raw(j, ",");
	jbool(j, "cross_mounts", s->opt.cross_mounts);
	raw(j, ",");
	jbool(j, "ignore_noatime", s->opt.ignore_noatime);
	raw(j, ",");
	if (s->opt.mode == SCAN_FULL) {
		key(j, "chunker");
		str(j, chunker_name(s->hash));
	} else {
		raw(j, "\"chunker\":null");
	}
	raw(j, "}\n");
	/* One line per content. */
	VEC(pp) ps = {0};
	for (size_t k = 0; k < rep->contents.n; k++) {
		scan_content *c = rep->contents.v[k];
		ps.n = 0;
		for (size_t i = 0; i < c->files.n; i++) {
			scan_file *f = c->files.v[i];
			f->rep_seen = false;
			for (int32_t p = f->rep_first; p >= 0; p = rep->next[p])
				vec_push(&ps, ((pp){scan_path_of(s, p), f}));
		}
		if (ps.n > 1)
			qsort(ps.v, ps.n, sizeof *ps.v, by_path);
		raw(j, "{\"t\":\"content\",");
		jint(j, "size", c->size);
		raw(j, ",");
		jint(j, "copies", (int64_t)ps.n);
		raw(j, ",");
		jint(j, "inodes", (int64_t)c->files.n);
		raw(j, ",");
		jint(j, "wasted", c->wasted);
		raw(j, ",\"paths\":[");
		for (size_t i = 0; i < ps.n; i++) {
			scan_file *f = ps.v[i].f;
			if (i > 0)
				raw(j, ",");
			raw(j, "{\"path\":");
			path(j, ps.v[i].path);
			raw(j, ",\"ext\":");
			char e[16];
			str(j, scan_ext_of(base_name(ps.v[i].path), e));
			int num = f->rep_original;
			raw(j, ",");
			jint(j, "file", num);
			int64_t waste = 0;
			bool first = !f->rep_seen;
			if (first) {
				waste = f->rep_waste;
				f->rep_seen = true;
			}
			raw(j, ",");
			jint(j, "wasted", waste);
			if (f->npaths > 1)
				raw(j, ",\"link\":true");
			if (first && num > 0) {
				if (f->unknown) {
					raw(j, ",\"shared\":null");
				} else {
					raw(j, ",");
					jint(j, "shared", f->shared);
				}
			}
			raw(j, "}");
			free(ps.v[i].path);
		}
		raw(j, "]}\n");
	}
	vec_free(&ps);
	/* The footer. */
	raw(j, "{\"t\":\"footer\",");
	jbool(j, "complete", rep->complete);
	raw(j, ",");
	str_or_null(j, "stopped_by", scan_stop_word(rep->stopped_by));
	raw(j, ",");
	jbool(j, "walk_finished", rep->walked);
	raw(j, ",\"stopped\":");
	rfc3339(when, wall_ns());
	str(j, when);
	raw(j, ",\"mode\":");
	str(j, mode);
	const scan_totals *t = &rep->totals;
	raw(j, ",\"totals\":{");
	struct {
		const char *k;
		int64_t v;
	} tots[] = {{"paths", t->paths},
	            {"inodes", t->inodes},
	            {"contents", t->contents},
	            {"groups", t->groups},
	            {"extra_copies", t->extra_copies},
	            {"bytes", t->bytes},
	            {"wasted_files", t->wasted_files},
	            {"link_paths", t->link_paths},
	            {"clones", t->clones},
	            {"edited_clones", t->edited_clones},
	            {"clone_bytes", t->clone_bytes},
	            {"clone_unknown", t->clone_unknown},
	            {"records_files", t->records_files},
	            {"records_dirs", t->records_dirs},
	            {"records_links", t->records_links},
	            {"empty_paths", t->empty_paths},
	            {"not_read_dataless", t->not_read_dataless},
	            {"unreadable", t->unreadable},
	            {"changed", t->changed},
	            {"errors", t->errors},
	            {"bytes_read", t->bytes_read},
	            {"bytes_skipped", t->bytes_skipped},
	            {"not_reached", t->not_reached},
	            {"not_reached_bytes", t->not_reached_bytes}};
	for (size_t i = 0; i < QC_LEN(tots); i++) {
		if (i > 0)
			raw(j, ",");
		jint(j, tots[i].k, tots[i].v);
	}
	raw(j, "},\"chunks\":");
	if (!rep->has_chunks) {
		raw(j, "null");
	} else {
		const scan_chunk_totals *ct = &rep->chunks;
		struct {
			const char *k;
			int64_t v;
		} cts[] = {{"chunks", ct->chunks},
		           {"distinct", ct->distinct},
		           {"bytes", ct->bytes},
		           {"distinct_bytes", ct->distinct_bytes},
		           {"wasted_chunks", ct->wasted_chunks},
		           {"shared_dup_bytes", ct->shared_dup_bytes},
		           {"revfs_objects", ct->revfs_objects},
		           {"revfs_object_bytes", ct->revfs_object_bytes},
		           {"revfs_on_disk_4k", ct->revfs_on_disk_4k}};
		raw(j, "{");
		for (size_t i = 0; i < QC_LEN(cts); i++) {
			if (i > 0)
				raw(j, ",");
			jint(j, cts[i].k, cts[i].v);
		}
		raw(j, "}");
	}
	raw(j, ",\"tables\":{\"ext\":");
	write_rows(s, j, &rep->ext);
	raw(j, ",\"size\":");
	write_rows(s, j, &rep->size);
	raw(j, "},\"roots\":[");
	for (size_t i = 0; i < s->roots.n; i++) {
		scan_root *r = s->roots.v[i];
		scan_group *g = r->group;
		if (i > 0)
			raw(j, ",");
		raw(j, "{\"profile\":");
		str(j, g->hdd ? "hdd" : "ssd");
		raw(j, ",\"profile_from\":");
		str(j, g->how);
		raw(j, ",");
		jint(j, "disk", g->n);
		raw(j, ",\"atime\":");
		str(j, r->atime);
		raw(j, ",\"fs\":");
		str(j, scan_fs_name(r->vol.type));
		raw(j, ",\"clone_check\":");
		str(j, r->clone_check);
		raw(j, ",");
		jint(j, "records", atomic_load(&r->records));
		raw(j, "}");
	}
	raw(j, "],\"errors_file\":");
	if (errlog_written(s->errs))
		str(j, "written");
	else
		raw(j, "null");
	raw(j, "}\n");
	jw_flush(j);
	sb_free(&j->b);
	int rc = 0;
	if (j->err != 0)
		rc = qerr_sys(err, j->err, "write", o->path);
	else if (fsync(o->fd) != 0)
		rc = qerr_sys(err, errno, "sync", o->path);
	if (close(o->fd) != 0 && rc == 0)
		rc = qerr_sys(err, errno, "close", o->path);
	o->fd = -1;
	return rc;
}
