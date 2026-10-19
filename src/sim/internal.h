/* internal.h: the simulated drives' insides, shared with their tests. */
#ifndef QCLONE_SIM_INTERNAL_H
#define QCLONE_SIM_INTERNAL_H

#include "sim/sim.h"

/* Go's max for int64: a function, so each argument is evaluated once
 * (base's QC_MAX evaluates them twice, which would schedule a command twice). */
static inline int64_t sim_max(int64_t a, int64_t b) { return a > b ? a : b; }

/* Go's time.Duration(s * float64(time.Second)): truncated toward zero. */
static inline int64_t sim_secs(double s) { return (int64_t)(s * (double)NS_S); }

/* Model is the drive's queue in virtual time: every instant is ns since the
 * drive's clock started. Zero it (or sim_model_init) to start; Go's zero
 * Model is ready to use, and so is this one once its mutex is made. */
typedef struct {
	pthread_mutex_t mu;
	int64_t free[2];         /* when each bandwidth server is next idle: [0] all data, or fresh when served apart; [1] old, apart */
	VEC(int64_t) slots;      /* when each of the drive's busy command slots is next free (a min-heap, at most slots) */
	int64_t admit;           /* when the last command got into the drive: the host's queue is first come, first served */
} sim_model;

void sim_model_init(sim_model *m);
void sim_model_destroy(sim_model *m);

/* read returns when a read of n bytes in region r, issued at start, ends:
 * cut into commands of p->max_transfer, all issued at once, it ends with its
 * last one. */
int64_t sim_model_read(sim_model *m, const sim_profile *p, int64_t start, sim_region r, int64_t n);

/* badSector says whether the 4 KiB sector at index i of the file named key
 * is unreadable. */
bool sim_profile_bad_sector(const sim_profile *p, const char *key, int64_t size, int64_t i);

struct sim_device {
	sim_profile p;
	sim_model m;
	int64_t start; /* mono_ns when the drive started: the model's zero */

	pthread_mutex_t mu;
	devstat_stats stats;
};

/* A read waiting for the actuator. */
typedef struct {
	const void *id;
	int64_t at; /* where it starts on the disk */
} sim_hdd_waiter;

struct sim_hdd {
	sim_hdd_profile p;

	pthread_mutex_t mu;
	pthread_cond_t cond;
	bool busy;                     /* the actuator is serving a read */
	VEC(sim_hdd_waiter) queue;     /* reads waiting, in the order they came */
	int64_t head;
	int attempts[SIM_WEAK_MAX];    /* reads that touched each weak stretch */
	int64_t seeks;
	int64_t travel;

	pthread_mutex_t stats_mu; /* the counters never wait for the actuator, as a real disk's don't */
	devstat_stats stats;
};

/* cost is the time to move the head to at and read n bytes; the caller
 * holds d->mu. */
int64_t sim_hdd_cost(sim_hdd *d, int64_t at, int64_t n);

#endif
