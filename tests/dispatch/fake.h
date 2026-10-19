/* fake.h: a caller for the dispatcher's tests: files in memory, reads that
 * take as long as the test says, and checks on what the dispatcher does
 * (every byte read once, references balanced, front to back's order and
 * window). */
#ifndef QCLONE_TESTS_DISPATCH_FAKE_H
#define QCLONE_TESTS_DISPATCH_FAKE_H

#include "t.h"

#include "dispatch/internal.h"

#define FAKE_UNIT 1024 /* bytes the coverage is counted in */

typedef struct fake fake;

typedef struct {
	dispatch_file df;
	fake *fk;
	int idx;
	int64_t from;    /* start's spans begin here (a file handed over mid-read) */
	int64_t slow_ns; /* each read of it takes this long (0: the fake's default) */
	_Atomic int64_t refs;
	atomic_int started, zeroed, abandoned, bad_refs;
	atomic_bool listed; /* started: the display may ask about it (as the caller's active list) */
	atomic_bool gone;

	pthread_mutex_t mu;
	int64_t cursor;      /* consumed in order */
	uint8_t *hits;       /* per FAKE_UNIT: reads that covered it */
	uint8_t *done_units; /* finished, for the cursor */
	int64_t frontier;    /* front to back: the end of what's been handed out */
	char why[256];       /* the first thing the checks found wrong */
} fake_file;

struct fake {
	dispatch *d;
	dispatch_caller caller;
	fake_file **files;
	int nfiles;
	int64_t fast_ns;      /* a read's time, unless the file says otherwise */
	bool jitter;          /* fast reads take 0..3 times fast_ns, by offset */
	bool check_prefix;    /* front to back: handed out is always a prefix, within the window */
	bool expect_scatter;  /* without it: note when a file's hand-outs weren't a prefix */
	atomic_int scattered; /* times a hand-out left a gap before it */
	atomic_int troubles;
	char trouble_why[128];
	pthread_mutex_t mu;
	_Atomic int64_t bytes;
	/* read_at, for measuring the queue: slots drive command slots, each read
	 * taking at_ns (0: no limit); at_slow_ns: every read_at takes this long. */
	int slots;
	int64_t ticket, served;
	pthread_cond_t slot_c;
	int64_t at_ns, at_slow_ns;
	atomic_int opened;
};

void fake_init(fake *fk);
void fake_destroy(fake *fk); /* the files too */
fake_file *fake_add(fake *fk, int64_t size, uint64_t key);
/* fake_push pushes every file and closes the queue. */
void fake_push_all(fake *fk, bool close);
/* fake_check: every started file released once, refs 0, every byte read once
 * (gone files excepted); the dispatcher idle. Fails the test otherwise. */
void fake_check(fake *fk, bool all_started);

#endif
