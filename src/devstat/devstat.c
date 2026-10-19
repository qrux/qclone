/* devstat.c: see devstat.h. The platform's devstat_for_path is in
 * devstat_darwin.c, devstat_linux.c or devstat_other.c. */
#include "devstat.h"

/* Go's time.Duration.Seconds, to the same rounding. */
static double secs(int64_t d)
{
	int64_t sec = d / NS_S, nsec = d % NS_S;
	return (double)sec + (double)nsec / 1e9;
}

devstat_info devstat_source_info(const devstat_source *s)
{
	devstat_info zero = {0};
	if (s == NULL || s->info == NULL)
		return zero;
	return s->info(s->ctx);
}

int devstat_source_stats(const devstat_source *s, devstat_stats *out, qerr *err)
{
	if (!devstat_source_ok(s))
		return qerr_set(err, 0, "no statistics");
	return s->stats(s->ctx, out, err);
}

void devstat_source_close(devstat_source *s)
{
	if (s == NULL)
		return;
	if (s->close)
		s->close(s->ctx);
	memset(s, 0, sizeof *s);
}

static uint64_t sub(uint64_t b, uint64_t a)
{
	if (b < a)
		return 0; /* counters reset (disk re-attached) */
	return b - a;
}

devstat_rates devstat_diff(devstat_stats a, devstat_stats b, int64_t dt)
{
	devstat_rates r = {0};
	double s = secs(dt);
	if (s <= 0)
		return r;
	r.read_bps = (double)sub(b.read_bytes, a.read_bytes) / s;
	r.write_bps = (double)sub(b.write_bytes, a.write_bytes) / s;
	r.read_iops = (double)sub(b.read_ops, a.read_ops) / s;
	r.write_iops = (double)sub(b.write_ops, a.write_ops) / s;
	r.read_errors = sub(b.read_errors, a.read_errors);
	r.write_errors = sub(b.write_errors, a.write_errors);
	r.retries = sub(b.read_retries, a.read_retries) + sub(b.write_retries, a.write_retries);
	int64_t rt = b.read_time - a.read_time;
	int64_t wt = b.write_time - a.write_time;
	if (rt < 0)
		rt = 0;
	if (wt < 0)
		wt = 0;
	uint64_t n = sub(b.read_ops, a.read_ops);
	if (n > 0)
		r.read_latency = rt / (int64_t)n;
	n = sub(b.write_ops, a.write_ops);
	if (n > 0)
		r.write_latency = wt / (int64_t)n;
	r.queue_depth = secs(rt + wt) / s;
	return r;
}
