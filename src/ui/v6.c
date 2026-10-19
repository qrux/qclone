/* v6.c: v6's lines (spec v6.2 5.15, without its signing and mismatch lines,
 * which went with the hash records in qclone-v7.3): the phase of a spinning
 * source, the reorder buffer, and a disk's problem state. ASCII, like the
 * rest. */
#include "ui/internal.h"

static int imax(int a, int b) { return a > b ? a : b; }

/* spinner replaces READS, FLYING and SLOW when the source is spinning: none
 * of v5's lanes run there. */
void ui_spinner(renderer *r, line_vec *out)
{
	const status_snapshot *s = r->s;
	ui_line *l = ui_nl(r);
	ui_line_add(l, ST_BCYAN, " PHASE  ");
	ui_line_add(l, ST_BOLD, status_str(s->phase));
	vec_push(out, l);
	if (status_str(s->mode)[0] != 0) /* a scan: its stalls and deferred files are in its own lines */
		return;
	if (s->skipped_ranges == 0)
		ui_line_add(l, ST_GRAY, "   nothing skipped");
	else
		ui_line_addf(l, ST_PLAIN, "   %s skipped, %s", ui_plural(s->skipped_ranges, "range").s, ui_bytes(s->skipped_bytes).s);
	if (ui_eq(s->phase, "sweep")) {
		ui_line_addf(l, ST_PLAIN, "   skip %s", ui_bytes(s->skip_size).s);
		if (s->sweeps > 1)
			ui_line_addf(l, ST_GRAY, "   sweep %d", s->sweeps);
	} else if (ui_eq(s->phase, "gentle return")) {
		ui_line_addf(l, ST_PLAIN, "   got back %s", ui_bytes(s->returned).s);
	} else if (ui_eq(s->phase, "grind")) {
		ui_line_addf(l, ST_PLAIN, "   got back %s, ground %s", ui_bytes(s->returned).s, ui_bytes(s->ground).s);
	}
}

/* v6 lines after the readers: buffer, problems. */
void ui_v6(renderer *r, line_vec *out)
{
	const status_snapshot *s = r->s;
	if (s->ordered) {
		ui_line *l = ui_nl(r);
		ui_line_add(l, ST_BCYAN, " BUFFER ");
		int64_t ram = s->buffer_held - s->scratch_held;
		ui_line_addf(l, ST_PLAIN, "RAM %s of %s", ui_bytes(ram).s, ui_bytes(s->buffer_ram).s);
		if (s->scratch_cap > 0)
			ui_line_addf(l, ST_PLAIN, "   scratch %s of %s", ui_bytes(s->scratch_held).s, ui_bytes(s->scratch_cap).s);
		if (s->units > 1) {
			ui_line_addf(l, ST_PLAIN, "   unit %s of %s", ui_count(s->units_in).s, ui_count(s->units).s);
			if (status_str(s->unit_now)[0] != 0) {
				ui_line_add(l, ST_PLAIN, ": ");
				char *c = ui_clean(s->unit_now);
				ui_line_add(l, ST_BOLD, ui_keep(r, ui_trunc_left(c, imax(r->W - l->w - 4, 8))));
				free(c);
			}
		}
		ui_line_addf(l, ST_GRAY, "   %s layout, %s", status_str(s->layout), ui_batches(s->batches).s);
		if (s->writer_waiting && !s->done)
			ui_line_add(l, ST_GRAY, ", writer waiting for reads");
		vec_push(out, l);
	}
	if (status_str(s->dst_problem)[0] != 0) {
		ui_line *l = ui_nl(r);
		ui_line_add(l, ST_BRED, " PROBLEM ");
		char *c = ui_clean(s->dst_problem);
		char *t = xasprintf("destination: %s; stopped: qclone doesn't write to a disk with a problem", c);
		ui_line_add(l, ST_RED, ui_keep(r, ui_trunc_right(t, imax(r->W - 9, 8))));
		free(t);
		free(c);
		vec_push(out, l);
	} else if (status_str(s->src_problem)[0] != 0) {
		ui_line *l = ui_nl(r);
		ui_line_add(l, ST_BYELLOW, " PROBLEM ");
		char *c = ui_clean(s->src_problem);
		char *t = xasprintf("source: %s; nothing is written to it", c);
		ui_line_add(l, ST_YELLOW, ui_keep(r, ui_trunc_right(t, imax(r->W - 9, 8))));
		free(t);
		free(c);
		vec_push(out, l);
	}
}

/* ui_summary_v6 is the end-of-run lines v6 adds. No paths. */
void ui_summary_v6(const status_snapshot *s, strvec *out)
{
	char nb[32];
	if (s->verified > 0) {
		char *l = xasprintf("qclone: %s %s read back from the destination and checked (--verify).",
		                    ui_count(s->verified).s, ui_noun(s->verified, "file", nb, sizeof nb));
		vec_push(out, l);
	}
	if (status_str(s->phase)[0] != 0) {
		sbuf l = {0};
		sb_printf(&l, "qclone: spinning source: %s", ui_plural(s->sweeps, "sweep").s);
		if (s->skipped_ranges > 0)
			sb_printf(&l, ", %s skipped (%s); the gentle return got back %s, the grind %s",
			          ui_plural(s->skipped_ranges, "range").s, ui_bytes(s->skipped_bytes).s, ui_bytes(s->returned).s,
			          ui_bytes(s->ground).s);
		else
			sb_add(&l, ", nothing skipped");
		if (status_str(s->erc)[0] != 0)
			sb_printf(&l, "; error recovery: %s", s->erc);
		sb_add(&l, ".");
		vec_push(out, sb_take(&l));
	}
	if (s->ordered) {
		sbuf l = {0};
		sb_printf(&l, "qclone: spinning destination: written in the %s layout, one file after another, in %s",
		          status_str(s->layout), ui_batches(s->batches).s);
		if (s->batches > 0)
			sb_printf(&l, " (flushes %s in all)", ui_duration(ui_round_dur(s->flush_time, NS_MS)).s);
		sb_printf(&l, "; the buffer peaked at %s", ui_bytes(s->buffer_peak).s);
		sb_add(&l, ".");
		vec_push(out, sb_take(&l));
		int64_t n = s->landed_adjacent + s->landed_apart;
		if (n > 0 || s->landed_split > 0) {
			char *t = xasprintf("qclone: on the destination's disk, %s of %s landed right after the file before; %s in more than one piece.",
			                    ui_count(s->landed_adjacent).s, ui_plural(n, "file").s, ui_plural(s->landed_split, "file").s);
			vec_push(out, t);
		}
	}
	if (status_str(s->dst_problem)[0] != 0)
		vec_push(out, xasprintf("qclone: stopped: the destination has a problem (%s); nothing more was written to it.", s->dst_problem));
	else if (status_str(s->src_problem)[0] != 0)
		vec_push(out, xasprintf("qclone: the source has a problem (%s): nothing was written to it.", s->src_problem));
}

ui_text ui_batches(int64_t n)
{
	ui_text t;
	if (n == 1)
		snprintf(t.s, sizeof t.s, "1 batch");
	else
		snprintf(t.s, sizeof t.s, "%s batches", ui_count(n).s);
	return t;
}
