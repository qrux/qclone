/* internal.h: the meter's insides, shared with its tests. */
#ifndef QCLONE_RATE_INTERNAL_H
#define QCLONE_RATE_INTERNAL_H

#include "rate/rate.h"

typedef struct {
	int64_t t;
	int64_t cum; /* total bytes after this event */
} rate_event;

struct rate_meter {
	pthread_mutex_t mu;
	int64_t start;
	int64_t first;
	VEC(rate_event) ev;
	size_t head;
	rate_event floor; /* the newest event pruned from ev; at start before any pruning */
	int64_t total;
	int count; /* completions recorded */
	int64_t min_window;
	int min_events;
};

#endif
