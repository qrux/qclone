/* display.c: what the scan shows on the terminal: lines as it goes, and the
 * summary at the end (5.17.4-8). */
#include "scan/internal.h"

#include "ui/ui.h"

#include <sys/resource.h>
#include <unistd.h>

int scan_num_cpu(void)
{
	long n = sysconf(_SC_NPROCESSORS_ONLN);
	return n > 0 ? (int)n : 1;
}

/* scan_poll_disks samples each disk's counters, for the display, and puts a
 * disk whose own error or retry counters moved in the problem state
 * (5.7.2). */
void scan_poll_disks(scan *s, int64_t now)
{
	for (size_t i = 0; i < s->groups.n; i++) {
		scan_group *g = s->groups.v[i];
		if (g->watch != NULL && status_watcher_poll(g->watch, now, false)) {
			status_device_view v = status_watcher_view(g->watch);
			char *why = xasprintf("%s counted %llu errors and %llu retries", g->name, (unsigned long long)v.errors,
			                      (unsigned long long)v.retries);
			scan_group_trouble(g, why);
			free(why);
		}
	}
}

static const char *profile_word(scan_group *g) { return g->hdd ? "hdd" : "ssd"; }

static void term_write(scan *s, const char *text, size_t n)
{
	if (s->opt.term == NULL)
		return;
	pthread_mutex_lock(&s->term_mu);
	s->opt.term(s->opt.term_ctx, text, n);
	pthread_mutex_unlock(&s->term_mu);
}

/* scan_say writes a line on the terminal. */
void scan_say(scan *s, const char *fmt, ...)
{
	if (s->opt.term == NULL)
		return;
	sbuf b = {0};
	va_list ap;
	va_start(ap, fmt);
	sb_vprintf(&b, fmt, ap);
	va_end(ap);
	sb_addc(&b, '\n');
	term_write(s, b.s, b.n);
	sb_free(&b);
}

/* text is one formatted value, by value (as ui_text), for the summary's
 * phrases. */
typedef struct {
	char s[UI_TEXT + 64];
} text;

/* pct is part of whole as a whole percentage. */
static text pct(int64_t part, int64_t whole)
{
	text t;
	if (whole <= 0)
		snprintf(t.s, sizeof t.s, "0%%");
	else
		snprintf(t.s, sizeof t.s, "%lld%%", (long long)(part * 100 / whole));
	return t;
}

static text plural(int64_t n, const char *word)
{
	text t;
	if (n == 1) {
		snprintf(t.s, sizeof t.s, "1 %s", word);
		return t;
	}
	if (str_has_suffix(word, "copy") || str_has_suffix(word, "entry")) {
		snprintf(t.s, sizeof t.s, "%s %.*sies", ui_count(n).s, (int)strlen(word) - 1, word);
		return t;
	}
	snprintf(t.s, sizeof t.s, "%s %ss", ui_count(n).s, word);
	return t;
}

const char *scan_fs_name(const char *t) { return t == NULL || t[0] == 0 ? "unknown" : t; }

/* table writes one of the two tables (5.17.5-6): files, total size, wasted
 * by whole copies, wasted by shared chunks. */
static void table(scan *s, const char *title, const scan_rows *rows, size_t cap)
{
	bool full = s->opt.mode == SCAN_FULL;
	sbuf b = {0};
	sb_printf(&b, "%-16s %13s %10s %14s %14s\n", title, "files", "total", "wasted:copies", "wasted:chunks");
	size_t shown = rows->n;
	scan_row rest = {.name = "(all others)"};
	bool has_rest = false;
	if (cap > 0 && rows->n > cap) {
		shown = cap;
		has_rest = true;
		for (size_t i = cap; i < rows->n; i++) {
			rest.files += rows->v[i].files;
			rest.bytes += rows->v[i].bytes;
			rest.wasted_files += rows->v[i].wasted_files;
			rest.wasted_chunks += rows->v[i].wasted_chunks;
		}
	}
	for (size_t i = 0; i <= shown; i++) {
		const scan_row *r;
		if (i < shown)
			r = &rows->v[i];
		else if (has_rest)
			r = &rest;
		else
			break;
		sb_printf(&b, "  %-14s %13s %10s %14s %14s\n", r->name, ui_count(r->files).s, ui_bytes(r->bytes).s,
		          ui_bytes(r->wasted_files).s, full ? ui_bytes(r->wasted_chunks).s : "not measured");
	}
	if (has_rest && s->duplog != NULL)
		sb_printf(&b, "  (the dup log's footer has all %s rows)\n", ui_count((int64_t)rows->n).s);
	term_write(s, b.s, b.n);
	sb_free(&b);
}

int64_t scan_index_bytes(scan *s)
{
	int64_t n = 0;
	if (s->idx != NULL)
		n += atomic_load(&s->idx->bytes);
	for (int i = 0; i < SCAN_CANDIDATES; i++)
		if (s->study_idx[i] != NULL)
			n += atomic_load(&s->study_idx[i]->bytes);
	return n;
}

static text noatime_note(int64_t n)
{
	text t = {{0}};
	if (n != 0)
		snprintf(t.s, sizeof t.s, " (%s of them not noatime)", ui_count(n).s);
	return t;
}

/* kinds is "1,204 files, 3 folders and 2 links" (the kinds that aren't 0). */
static text kinds(int64_t files, int64_t dirs, int64_t links)
{
	text parts[3];
	int n = 0;
	if (files > 0)
		parts[n++] = plural(files, "file");
	if (dirs > 0)
		parts[n++] = plural(dirs, "folder");
	if (links > 0)
		parts[n++] = plural(links, "link");
	text t;
	switch (n) {
	case 0:
		snprintf(t.s, sizeof t.s, "none");
		break;
	case 1:
		t = parts[0];
		break;
	case 2:
		snprintf(t.s, sizeof t.s, "%s and %s", parts[0].s, parts[1].s);
		break;
	default:
		snprintf(t.s, sizeof t.s, "%s, %s and %s", parts[0].s, parts[1].s, parts[2].s);
	}
	return t;
}

/* records_lines is the record count, and when it isn't 0, the command that
 * removes them, naming the real scanned folders (5.14.3, Q's decision A). */
static void records_lines(scan *s)
{
	int64_t rf = atomic_load(&s->c.record_files), rd = atomic_load(&s->c.record_dirs),
	        rl = atomic_load(&s->c.record_links);
	if (rf + rd + rl == 0) {
		scan_say(s, "records: none");
		return;
	}
	if (s->roots.n == 1) {
		scan_say(s, "records: %s carry user.qrux.revfs.* attributes (left as they were)", kinds(rf, rd, rl).s);
	} else {
		sbuf b = {0};
		for (size_t i = 0; i < s->roots.n; i++) {
			scan_root *r = s->roots.v[i];
			if (atomic_load(&r->records) > 0) {
				if (b.n > 0)
					sb_add(&b, "; ");
				sb_printf(&b, "root %d: %s", r->n,
				          kinds(atomic_load(&r->rec_files), atomic_load(&r->rec_dirs), atomic_load(&r->rec_links)).s);
			}
		}
		scan_say(s, "records: %s (left as they were)", sb_str(&b));
		sb_free(&b);
	}
	sbuf args = {0};
	bool cross = false;
	for (size_t i = 0; i < s->roots.n; i++) {
		scan_root *r = s->roots.v[i];
		if (atomic_load(&r->records) == 0)
			continue;
		if (r->vol.read_only) {
			scan_say(s, "  root %d's volume is mounted read-only; remount it read-write to remove them", r->n);
			continue;
		}
		char *q = ui_shell_quote(r->abs);
		if (args.n > 0)
			sb_addc(&args, ' ');
		sb_add(&args, q);
		free(q);
		cross = cross || atomic_load(&r->crossed);
	}
	if (args.n > 0) {
		scan_say(s, "  to remove them:  qclone --remove-revfs-xattrs --apply%s %s", cross ? " --cross-mounts" : "",
		         args.s);
		scan_say(s, "  (without --apply it only counts)");
	}
	sb_free(&args);
}

/* scan_cpu_bound_now: the process used most of every core while it read
 * (5.8.8): the chunkers and BLAKE3 couldn't keep up with the disks. */
bool scan_cpu_bound_now(scan *s)
{
	struct rusage ru;
	if (getrusage(RUSAGE_SELF, &ru) != 0)
		return false;
	double cpu = (double)ru.ru_utime.tv_sec * 1e9 + (double)ru.ru_utime.tv_usec * 1e3 +
	             (double)ru.ru_stime.tv_sec * 1e9 + (double)ru.ru_stime.tv_usec * 1e3;
	int64_t wall = mono_ns() - s->started;
	return wall > 0 && cpu > 0.8 * (double)wall * scan_num_cpu();
}

/* scan_record_summary is the end of --record-hashes on the terminal (spec
 * qclone-9.1 W2): counts only, and the ROOTs' and error file's paths. */
void scan_record_summary(scan *s)
{
	if (s->opt.term == NULL)
		return;
	int stop = scan_stopped(s);
	int64_t found = atomic_load(&s->c.inodes);
	int64_t nw = atomic_load(&s->c.rec_new), nr = atomic_load(&s->c.rec_replaced);
	int64_t fresh = atomic_load(&s->c.rec_fresh);
	if (stop != STOP_NONE)
		scan_say(s, "%s: the records written stay; files not reached have none yet, and a rerun skips the fresh ones",
		         stop == STOP_MEMORY ? "stopped at the memory budget" : "stopped (Ctrl-C)");
	scan_say(s, "record-hashes: %s, %s on %s", plural((int64_t)s->roots.n, "root").s,
	         plural((int64_t)s->groups.n, "disk").s, s->groups.n == 1 ? "one disk" : "read together");
	for (size_t i = 0; i < s->roots.n; i++) {
		scan_root *r = s->roots.v[i];
		scan_group *g = r->group;
		char *q = ui_shell_quote(r->abs);
		scan_say(s, "root %d %s: %s, %s; disk %d (%s)", r->n, q, profile_word(g),
		         strcmp(g->how, "flag") == 0 ? "set by --medium-src" : "from the disk", g->n, g->name);
		free(q);
	}
	scan_say(s, "%s %s, %s, %s and %s (no records: not followed, not opened); %s not entered",
	         plural(found, "file").s, scan_all_walked(s) ? "found" : "found so far",
	         plural(atomic_load(&s->c.dirs), "folder").s, plural(atomic_load(&s->c.links), "symlink").s,
	         plural(atomic_load(&s->c.fifos) + atomic_load(&s->c.sockets) + atomic_load(&s->c.devices) +
	                    atomic_load(&s->c.others),
	                "other entry")
	             .s,
	         plural(atomic_load(&s->c.mounts_not_entered), "mount point").s);
	scan_say(s, "records: %s written (%s new, %s replacing an old one); %s already fresh, not read",
	         ui_count(nw + nr).s, ui_count(nw).s, ui_count(nr).s, ui_count(fresh).s);
	scan_say(s, "no record: %s unreadable, %s changed while read, %s modified in the future, %s couldn't be written, "
	            "%s dataless (not downloaded)",
	         ui_count(atomic_load(&s->c.unreadable)).s, ui_count(atomic_load(&s->c.changed)).s,
	         ui_count(atomic_load(&s->c.rec_future)).s, ui_count(atomic_load(&s->c.rec_write_failed)).s,
	         ui_count(atomic_load(&s->c.dataless)).s);
	int64_t bytes_read = atomic_load(&s->c.bytes_read), took = s->read_end - s->started;
	text avg = {{0}};
	if (took > 0)
		snprintf(avg.s, sizeof avg.s, ", %s", ui_rate((double)bytes_read / ((double)took / 1e9)).s);
	scan_say(s, "%s read in %s%s", ui_bytes(bytes_read).s, ui_clock(took).s, avg.s);
	int64_t nerr = errlog_count(s->errs);
	char *q = ui_shell_quote(s->err_path);
	if (nerr > 0)
		scan_say(s, "%s: see %s", plural(nerr, "error").s, q);
	else if (errlog_written(s->errs))
		scan_say(s, "errors: none (notes in %s)", q);
	else
		scan_say(s, "errors: none");
	free(q);
}

/* scan_summary is the end of a scan on the terminal (5.17.4). It lists no
 * file: the only paths in it are the ROOTs', the outputs' and the
 * record-removal command's, each quoted (5.17.8). */
void scan_summary(scan *s, scan_report *rep)
{
	if (s->opt.term == NULL)
		return;
	const scan_totals *t = &rep->totals;
	int64_t found = atomic_load(&s->c.inodes);
	const char *found_word = rep->walked ? "found" : "found so far";
	if (!rep->complete) {
		const char *what = rep->stopped_by == STOP_MEMORY ? "stopped at the memory budget" : "stopped (Ctrl-C)";
		const char *log = s->duplog != NULL ? "partial dup log written" : "no dup log asked for";
		scan_say(s, "%s: %s; counts cover the %s files read of %s %s", what, log, ui_count(t->inodes).s,
		         ui_count(found).s, found_word);
	}
	int64_t bytes_read = atomic_load(&s->c.bytes_read), bytes_found = atomic_load(&s->c.bytes_found);
	if (rep->stopped_by == STOP_MEMORY) {
		int64_t ib = scan_index_bytes(s);
		scan_say(s,
		         "stopped: the memory budget was reached (budget %s: index %s, file table %s, hold %s) after %s files "
		         "and %s read, of %s files and %s %s (%s of the bytes); rerun with a larger --buffer, or scan fewer "
		         "roots at once",
		         ui_bytes(s->budget).s, ui_bytes(ib).s, ui_bytes(scan_mem_now(s) - ib).s, ui_bytes(s->hold).s,
		         ui_count(atomic_load(&s->c.files_read)).s, ui_bytes(bytes_read).s, ui_count(found).s,
		         ui_bytes(bytes_found).s, found_word, pct(bytes_read, bytes_found).s);
	}
	const char *mode = "full";
	if (s->opt.mode == SCAN_FILES_ONLY) {
		scan_say(s, "files only: chunk-level sharing was NOT measured (no chunk counts, no RevFS prediction); run a "
		            "full scan once per drive");
		mode = "files-only";
	}
	scan_say(s, "scan: %s, %s on %s, %s", mode, plural((int64_t)s->roots.n, "root").s,
	         plural((int64_t)s->groups.n, "disk").s, s->groups.n == 1 ? "one disk" : "read together");
	for (size_t i = 0; i < s->roots.n; i++) {
		scan_root *r = s->roots.v[i];
		scan_group *g = r->group;
		char *q = ui_shell_quote(r->abs);
		scan_say(s, "root %d %s: %s, %s; disk %d (%s)", r->n, q, profile_word(g),
		         strcmp(g->how, "flag") == 0 ? "set by --medium-src" : "from the disk", g->n, g->name);
		free(q);
	}
	int64_t mounts = atomic_load(&s->c.mounts_not_entered) + atomic_load(&s->c.mounts_no_atime);
	scan_say(s, "%s, %s, %s (not followed), %s (not opened); %s not entered%s; %s not read", plural(found, "file").s,
	         plural(atomic_load(&s->c.dirs), "folder").s, plural(atomic_load(&s->c.links), "symlink").s,
	         plural(atomic_load(&s->c.fifos) + atomic_load(&s->c.sockets) + atomic_load(&s->c.devices) +
	                    atomic_load(&s->c.others),
	                "other entry")
	             .s,
	         plural(mounts, "mount point").s, noatime_note(atomic_load(&s->c.mounts_no_atime)).s,
	         plural(atomic_load(&s->c.dataless), "dataless file").s);
	int64_t took = s->read_end - s->started;
	text avg = {{0}};
	if (took > 0)
		snprintf(avg.s, sizeof avg.s, ", %s", ui_rate((double)bytes_read / ((double)took / 1e9)).s);
	scan_say(s, "%s read in %s%s, %s", ui_bytes(bytes_read).s, ui_clock(took).s, avg.s,
	         scan_cpu_bound_now(s) ? "CPU-bound" : "disk-bound");
	if (s->opt.mode == SCAN_FILES_ONLY)
		scan_say(s, "  %s skipped as unique sizes (not read)", ui_bytes(t->bytes_skipped).s);
	sbuf at = {0};
	for (size_t i = 0; i < s->roots.n; i++) {
		scan_root *r = s->roots.v[i];
		if (at.n > 0)
			sb_add(&at, "; ");
		if (strcmp(r->atime, "noatime") == 0)
			sb_printf(&at, "root %d kept (mounted noatime)", r->n);
		else if (strcmp(r->atime, "read-only") == 0)
			sb_printf(&at, "root %d kept (mounted read-only)", r->n);
		else
			sb_printf(&at, "root %d may be updated by the reads (mounted without noatime; --ignore-noatime)", r->n);
	}
	scan_say(s, "access times: %s", sb_str(&at));
	sb_free(&at);
	scan_say(s, "whole files: %s, %s; %s; %s with copies; %s; %s wasted", plural(t->paths, "path").s,
	         plural(t->inodes, "file").s, plural(t->contents, "content").s, ui_count(t->groups).s,
	         plural(t->extra_copies, "extra copy").s, ui_bytes(t->wasted_files).s);
	scan_say(s, "  empty files: %s (one group, wasting nothing)", plural(t->empty_paths, "path").s);
	scan_say(s, "  hard links: %s (no space)", plural(t->link_paths, "extra path").s);
	sbuf clone = {0};
	sb_printf(&clone, "  clones: %s whole (%s saved), %s edited or partial (%s saved)", ui_count(t->clones).s,
	          ui_bytes(t->clone_bytes_whole).s, ui_count(t->edited_clones).s, ui_bytes(t->clone_bytes_edited).s);
	if (t->clone_unknown > 0)
		sb_printf(&clone, "; clone status unknown: %s files, %s counted as wasted", ui_count(t->clone_unknown).s,
		          ui_bytes(rep->clone_unk_b).s);
	sbuf skipped = {0};
	for (size_t i = 0; i < s->roots.n; i++) {
		scan_root *r = s->roots.v[i];
		if (strcmp(r->clone_check, "skipped") == 0) {
			if (skipped.n > 0)
				sb_add(&skipped, ", ");
			sb_printf(&skipped, "skipped on root %d (%s can't clone)", r->n, scan_fs_name(r->vol.type));
		} else if (strcmp(r->clone_check, "not-run") == 0) {
			if (skipped.n > 0)
				sb_add(&skipped, ", ");
			sb_printf(&skipped, "not run on root %d (the scan was stopped)", r->n);
		}
	}
	if (skipped.n > 0)
		sb_printf(&clone, "; clone check %s", skipped.s);
	else
		sb_add(&clone, "; clone check done");
	scan_say(s, "%s", clone.s);
	sb_free(&clone);
	sb_free(&skipped);
	if (rep->has_chunks) {
		const scan_chunk_totals *ct = &rep->chunks;
		double ratio = ct->distinct_bytes > 0 ? (double)ct->bytes / (double)ct->distinct_bytes : 0;
		int64_t avg_chunk = ct->chunks > 0 ? ct->bytes / ct->chunks : 0;
		scan_say(s, "chunks: %s (%s distinct); %s, %s distinct; ratio %.2f; %s wasted, %s of it only chunks catch; avg %s",
		         ui_count(ct->chunks).s, ui_count(ct->distinct).s, ui_bytes(ct->bytes).s, ui_bytes(ct->distinct_bytes).s,
		         ratio, ui_bytes(ct->wasted_chunks).s, ui_bytes(QC_MAX((int64_t)0, ct->wasted_chunks - t->wasted_files)).s,
		         ui_bytes(avg_chunk).s);
		scan_say(s,
		         "revfs would store: %s objects, %s + %s frames; %s on disk at 4 KiB a block (an assumption: the "
		         "store's volume isn't known); manifests, the metadata database and the ledger not included",
		         ui_count(ct->revfs_objects).s, ui_bytes(ct->distinct_bytes).s,
		         ui_bytes(ct->revfs_object_bytes - ct->distinct_bytes).s, ui_bytes(ct->revfs_on_disk_4k).s);
	}
	table(s, "by extension", &rep->ext, 25);
	table(s, "by size", &rep->size, 0);
	records_lines(s);
	if (rep->top.n > 0) {
		sbuf top = {0};
		for (size_t i = 0; i < rep->top.n; i++) {
			scan_content *c = rep->top.v[i];
			if (i > 0)
				sb_add(&top, "; ");
			sb_printf(&top, "#%zu %s x %lld copies, %s wasted", i + 1, ui_bytes(c->size).s, (long long)c->paths,
			          ui_bytes(c->wasted).s);
		}
		scan_say(s, "largest waste by whole copies: %s", top.s);
		sb_free(&top);
	}
	for (size_t i = 0; i < s->groups.n; i++) {
		scan_group *g = s->groups.v[i];
		if (g->hdd) {
			scan_say(s, "disk %d (hdd): %s stalls, %s files deferred, %s files in more than one extent", g->n,
			         ui_count(atomic_load(&g->stalls)).s, ui_count(atomic_load(&g->deferred)).s,
			         ui_count(atomic_load(&g->fragmented)).s);
		} else if (g->d != NULL) {
			dispatch_stats st;
			dispatch_get_stats(g->d, mono_ns(), &st);
			sbuf l = {0};
			sb_printf(&l,
			          "disk %d (ssd): %s regions slow, %s probes (%s fresh); W %d, R %d, Q %d (%s); hold %s, peak %s; "
			          "open-files cap %s",
			          g->n, ui_count(st.quarantined).s, ui_count(st.probed).s, ui_count(st.probed_fresh).s,
			          st.tuner.readers, st.slow_lane, st.queue, st.queue_how ? st.queue_how : "",
			          ui_bytes(s->hold).s, ui_bytes(atomic_load(&s->hold_peak)).s, ui_count(g->open_cap).s);
			if (g->cap_why[0] != 0)
				sb_printf(&l, " (%s)", g->cap_why);
			sb_printf(&l, "; %s times a read waited for room in the hold", ui_count(st.ineligible).s);
			scan_say(s, "%s", l.s);
			sb_free(&l);
		}
		char *p = scan_group_problem(g);
		if (p[0] != 0)
			scan_say(s, "disk %d has a problem: %s", g->n, p);
		free(p);
	}
	scan_say(s, "memory: budget %s (the SSD hold %s of it), peak %s held", ui_bytes(s->budget).s, ui_bytes(s->hold).s,
	         ui_bytes(atomic_load(&s->mem_peak) + atomic_load(&s->hold_peak)).s);
	int64_t nerr = errlog_count(s->errs);
	char *q = ui_shell_quote(s->err_path);
	if (nerr > 0)
		scan_say(s, "%s: see %s", plural(nerr, "error").s, q);
	else if (errlog_written(s->errs))
		scan_say(s, "errors: none (notes in %s)", q);
	else
		scan_say(s, "errors: none");
	free(q);
	if (s->duplog != NULL) {
		q = ui_shell_quote(s->duplog->path);
		scan_say(s, "dup log: %s", q);
		free(q);
	}
}
