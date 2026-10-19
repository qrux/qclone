/* internal.h: the tuner's insides, shared with its tests. */
#ifndef QCLONE_TUNER_INTERNAL_H
#define QCLONE_TUNER_INTERNAL_H

#include "tuner/tuner.h"

typedef enum {
	PH_WARMUP,
	PH_BASE, /* measuring the current number */
	PH_CAND, /* measuring a candidate */
	PH_HOLD,
} tuner_phase;

struct tuner {
	pthread_mutex_t mu;
	tuner_config cfg;
	bool fixed;

	int w;             /* flying reads now */
	int64_t applied_at; /* when w last changed */
	tuner_phase phase;
	bool climbing; /* stepping up until a step stops paying */
	int base;      /* the incumbent during a check */
	double base_rate;
	VEC(int) plan; /* candidates left in this check */
	int64_t hold_until;
	bool starved;

	/* The measurement in progress: ops that began at or after since and ended
	 * at or after from. from < 0 until the window opens. */
	int64_t since, from;
	int64_t bytes;
	int ops;
	int64_t last_now;

	VEC(tuner_decision) history;
	int changes;
};

#endif
