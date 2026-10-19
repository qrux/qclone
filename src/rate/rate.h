/* rate.h: a transfer rate that does not read zero once bytes have moved.
 *
 * A plain "bytes in the last second" meter drops to zero whenever a read takes
 * longer than the window, and on a degraded SSD single reads can take seconds.
 * The meter instead measures from a baseline event: the window reaches back at
 * least min_window, and further if needed until it holds min_events completed
 * writes. While a read stalls, the window keeps growing, so the rate decays
 * toward the true average rather than snapping to zero.
 *
 * Times are int64 nanoseconds on one clock, the same for every call to one
 * meter (qclone uses mono_ns()); only their differences matter. */
#ifndef QCLONE_RATE_H
#define QCLONE_RATE_H

#include "base/base.h"

/* RATE_DEFAULT_MIN_WINDOW is the shortest span the rate is measured over. */
#define RATE_DEFAULT_MIN_WINDOW (4 * NS_S)
/* RATE_DEFAULT_MIN_EVENTS is how many completions the window must contain. */
#define RATE_DEFAULT_MIN_EVENTS 4

/* A meter is safe for concurrent use. */
typedef struct rate_meter rate_meter;

/* rate_new returns a meter whose clock starts at start (the caller's; free
 * it with rate_meter_free). */
rate_meter *rate_new(int64_t start);
/* rate_new_with returns a meter with a custom window (ns) and event floor
 * (under 1 counts as 1). */
rate_meter *rate_new_with(int64_t start, int64_t min_window, int min_events);
void rate_meter_free(rate_meter *m); /* NULL-safe */

/* rate_meter_add records n bytes completed at now (n <= 0: ignored). */
void rate_meter_add(rate_meter *m, int64_t n, int64_t now);

/* rate_meter_settled reports whether the rate is measured from a completion
 * rather than from the meter's start: before that, it counts all the time
 * since the start (say, a scan with nothing to copy yet) and reads low. */
bool rate_meter_settled(rate_meter *m);

/* rate_meter_rate returns whether there is a rate (false until the first
 * byte) and puts bytes per second at now in *bps (0 when false; bps may be
 * NULL). Once it returns true the rate is always positive. */
bool rate_meter_rate(rate_meter *m, int64_t now, double *bps);

/* rate_meter_average is total bytes over the time since start; false (and 0)
 * until the first byte. */
bool rate_meter_average(rate_meter *m, int64_t now, double *bps);

/* rate_meter_total returns the bytes recorded so far. */
int64_t rate_meter_total(rate_meter *m);

/* rate_meter_idle returns how long (ns) it has been since the last
 * completion (zero before the first). */
int64_t rate_meter_idle(rate_meter *m, int64_t now);

#endif
