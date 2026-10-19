/* sim.h: pretends the source is a degraded SSD or a spinning disk, for the
 * demo and the tests. It is never used unless asked for (qclone --simulate
 * degraded, failing, bridged, spinning or weak).
 *
 * The solid-state drive (sim_device) is modeled as one bandwidth server
 * shared by all reads (what the controller and its error-correction engine
 * can deliver in total) plus a floor on each read's own time (one read can
 * only go so fast, however idle the drive). So n reads in flight deliver
 * about min(n * op_rate, bandwidth): more reads help until the drive
 * saturates, which is the question qclone's tuner has to answer by
 * measurement on a real drive.
 *
 * The bridged drive adds what a real path has in front of the drive: macOS
 * cuts each read into commands of at most max_transfer bytes; the drive works
 * on slots commands at once and the rest wait in the host's queue, first come
 * first served; and inside the drive, old and fresh data are served apart, so
 * a fresh command that reaches the drive isn't held up by old ones, while one
 * still waiting in the host's queue is.
 *
 * The spinning disk (sim_hdd, spec v6.2 9.6) is described in its own section
 * below.
 *
 * Both are drives: the bytes are the real file's; only the time is modeled,
 * by really sleeping as long as the model says. The callers (copy mode's
 * engine and the scan) hold one as a sim_drive, a Go interface turned into a
 * struct of function pointers plus ctx. */
#ifndef QCLONE_SIM_H
#define QCLONE_SIM_H

#include "base/base.h"
#include "devstat/devstat.h"
#include "extent/extent.h"

/* --- the solid-state drive's profile ------------------------------------ */

/* Region is how one part of the drive behaves. */
typedef struct {
	double op_rate;   /* bytes/s a single read can reach on its own */
	double bandwidth; /* bytes/s the whole drive can deliver to all reads together */
	int64_t overhead; /* ns: fixed cost per read */
} sim_region;

/* Two regions are the same when every field is (Go compares the structs). */
static inline bool sim_region_eq(sim_region a, sim_region b)
{
	return a.op_rate == b.op_rate && a.bandwidth == b.bandwidth && a.overhead == b.overhead;
}

/* The size of sim_profile.old_marker, NUL included. */
#define SIM_MARKER 64

/* Profile maps files and offsets to regions. It holds no pointers: copy it
 * by value, as Go does. */
typedef struct {
	sim_region fast, slow;
	int64_t region_size;          /* big files are split into regions this size */
	double slow_share;            /* share of a big file's regions that are slow */
	char old_marker[SIM_MARKER];  /* any path component starting with this marks the whole file slow ("": none) */

	int bad_every;      /* in slow regions, about one 4 KiB sector in this many can't be read (0: none) */
	int64_t fail_delay; /* ns: how long a read that hits one takes to fail */

	int64_t max_transfer; /* the most bytes one command carries; a read is cut into commands this size (0: one command) */
	bool unpublished;     /* max_transfer isn't reported (info's max_read is 0), as on the real drive v5 ran on */
	int slots;            /* commands the drive works on at once; the rest wait in the host's queue (0: no limit) */
	bool apart;           /* old and fresh data have bandwidth of their own inside the drive */
} sim_profile;

/* Degraded is the case qclone was built for: about 2 MB/s in old regions at
 * rclone's default four transfers, and 500 MB/s in recently written ones.
 * Whether a real drive's slow regions scale with more reads in flight is
 * unknown; this one does, up to 8 MB/s. */
sim_profile sim_degraded(void);

/* Failing is Degraded with some sectors in its slow regions that can't be
 * read at all, as on a drive past saving: for the rescue demo. */
sim_profile sim_failing(void);

/* Bridged is a degraded SATA SSD behind a bridge, the shape of the drive v4
 * ran on: reads cut into 64 KiB commands, 32 commands in the drive at once,
 * old data at about 4 MB/s in all and never under 60 ms a command, fresh data
 * at 400 MB/s, and the two served apart inside the drive. */
sim_profile sim_bridged(void);

/* RegionFor says how the read at off in the file named key (a path relative
 * to its source root) behaves: p->slow or p->fast, by value. The marker test
 * lowercases each path component in ASCII (Go: strings.ToLower). */
sim_region sim_profile_region_for(const sim_profile *p, const char *key, int64_t size, int64_t off);

/* --- the drive and mapper interfaces ------------------------------------ */

/* sim_drive is a simulated source disk: a sim_device (a solid-state one) or
 * a sim_hdd. It is Go's sim.Drive interface (devstat.Source plus ReadAt) as a
 * value: a context pointer plus the implementation's functions, each of which
 * gets ctx back as its first argument. Copy it freely; copies share ctx.
 * sim_device_drive and sim_hdd_drive make one; a test may make its own that
 * wraps another (to record reads, or to fail some), forwarding to it.
 *
 *   info, stats  as devstat_source's (see devstat.h); sim_drive_source gives
 *          the drive as a devstat_source, for the display.
 *   close  devstat_source's close. NULL for the package's drives: as in Go,
 *          closing a simulated drive does nothing (whoever made it frees it
 *          with release, after every user is done). The display's watcher
 *          may therefore be handed the drive's source without taking it over.
 *   read_at  reads n bytes of the file named key (a path relative to its
 *          source root, the name the drive places and grades the file by),
 *          of size bytes, at off, from fd, into buf, taking as long as the
 *          simulated drive would: the bytes are fd's, read with pread, the
 *          time the model's. Returns the bytes read (fewer only at the end of
 *          the file), or -1 with err (may be NULL) filled: a simulated
 *          unreadable sector is EIO ("input/output error"); a real pread
 *          failure is "read <key>: <errno text>". Required.
 *   extents  Go's sim.Mapper: where the file named key, of size bytes, sits
 *          on the disk; fills out (emptied first) in file order. NULL when the
 *          drive doesn't map files (sim_device): the Go code's type assertion
 *          d.(sim.Mapper) becomes sim_drive_mapper.
 *   release  frees the drive. Called once, by its owner, after every other
 *          call has returned, through sim_drive_release. NULL: nothing to
 *          free (a wrapper that doesn't own what it wraps).
 *
 * Every function but release may be called from any thread, concurrently
 * with each other and themselves: copy mode's readers and the display all
 * use one drive at once; an implementation guards its own state.
 *
 * Identity: two sim_drive values are the same drive when their ctx are equal
 * (the scan groups ROOTs by simulated drive, as Go keys a map by the
 * interface value). A sim_drive whose read_at is NULL is the nil drive. */
typedef struct sim_drive {
	void *ctx;
	devstat_info (*info)(void *ctx);
	int (*stats)(void *ctx, devstat_stats *out, qerr *err);
	void (*close)(void *ctx);
	ssize_t (*read_at)(void *ctx, const char *key, int64_t size, int fd, void *buf, size_t n, int64_t off,
	                   qerr *err);
	void (*extents)(void *ctx, const char *key, int64_t size, extent_vec *out);
	void (*release)(void *ctx);
} sim_drive;

/* Mapper is a simulated disk that says where each file sits on it (Go's
 * sim.Mapper): extents as sim_drive's. */
typedef struct sim_mapper {
	void *ctx;
	void (*extents)(void *ctx, const char *key, int64_t size, extent_vec *out);
} sim_mapper;

/* True for a drive that can be read (not the zero, nil drive). */
static inline bool sim_drive_ok(const sim_drive *d) { return d != NULL && d->read_at != NULL; }

/* The drive as a devstat source (ctx, info, stats, close), sharing its ctx.
 * Its close is the drive's close (NULL for the package's drives), so handing
 * it to someone who closes it never frees the drive. */
devstat_source sim_drive_source(const sim_drive *d);

/* d->read_at(d->ctx, ...). */
ssize_t sim_drive_read_at(const sim_drive *d, const char *key, int64_t size, int fd, void *buf, size_t n,
                          int64_t off, qerr *err);

/* Go's m, ok := d.(sim.Mapper): true, with *out filled (may be NULL), when
 * the drive maps files; false (and *out zeroed) when it doesn't, or d is the
 * nil drive. */
bool sim_drive_mapper(const sim_drive *d, sim_mapper *out);

/* Calls d->release (if any) and zeroes *d. NULL-safe; releasing the zeroed
 * copy again is harmless, but only one copy of a drive may be released. */
void sim_drive_release(sim_drive *d);

/* --- the solid-state drive ---------------------------------------------- */

/* Device runs the model in real time and counts what it did, so it can stand
 * in for the source disk in the display. Thread-safe. */
typedef struct sim_device sim_device;

/* NewDevice starts a simulated drive; its clock starts now. */
sim_device *sim_device_new(sim_profile p);
/* NULL-safe; after every user is done. */
void sim_device_free(sim_device *d);

/* ReadAt reads from fd as the simulated drive would: the bytes are real, the
 * time taken is the model's. A read touching an unreadable sector sleeps
 * fail_delay and fails with EIO. As sim_drive's read_at. */
ssize_t sim_device_read_at(sim_device *d, const char *key, int64_t size, int fd, void *buf, size_t n,
                           int64_t off, qerr *err);

/* Info: sim0, "simulated degraded SSD", simulated, Solid State, max_read the
 * profile's max_transfer (0 when unpublished). */
devstat_info sim_device_info(sim_device *d);
/* The counters so far; never fails. */
int sim_device_stats(sim_device *d, devstat_stats *out, qerr *err);
/* The device as a sim_drive (no extents; release is sim_device_free). */
sim_drive sim_device_drive(sim_device *d);

/* --- the spinning disk ---------------------------------------------------
 * HDD is a simulated spinning disk (spec v6.2 9.6): one actuator, so reads
 * are served one at a time, the queued one nearest the head first, as a
 * drive's command queue (NCQ) does; a seek that costs more the further the
 * head goes, plus half a revolution; reading through a short gap instead of
 * seeking; and weak sectors that stall the whole queue while the drive
 * retries, then fail or come back. Each file sits at a place on the disk
 * worked out from its name, so the disk's order is not the copy's order;
 * some files are in two pieces. Like Device, the bytes are the real file's;
 * only the time is modeled. */

/* Weak is a stretch of the disk that stalls each read touching it. */
typedef struct {
	int64_t at, len; /* device offsets */
	int64_t stall;   /* ns: how long each read touching it takes (the drive's retries) */
	int fails;       /* reads that fail before one succeeds; -1: they all fail */
} sim_weak;

/* The most weak stretches a profile holds (Go's slice has no limit; 24 is
 * the most any profile or test uses). */
#define SIM_WEAK_MAX 64

/* HDDProfile is how the simulated disk behaves. It holds no pointers: copy
 * it by value, as Go does (sim_hdd_new keeps its own copy). */
typedef struct {
	int64_t size;      /* bytes on the disk */
	double rate;       /* bytes/s read in sequence */
	int64_t seek_min;  /* ns: the shortest seek */
	int64_t seek_max;  /* ns: across the whole disk */
	int64_t rotation;  /* ns: one revolution: a seek waits half of one on average */
	int64_t near;      /* a gap forward this short is read through, not sought over */
	int frag_every;    /* about one file in this many is in two pieces (0: none) */
	sim_weak weak[SIM_WEAK_MAX];
	int nweak;
	double scale; /* modeled time is multiplied by this (tests run faster) */
} sim_hdd_profile;

/* Go's p.Weak = append(p.Weak, w). Fatal past SIM_WEAK_MAX. */
void sim_hdd_profile_add_weak(sim_hdd_profile *p, sim_weak w);

/* Spinning is a 7,200 rpm disk of 4 TB, at full speed (scale 1). */
sim_hdd_profile sim_spinning(void);

/* WeakSpinning is Spinning, made small (2 GiB) so the demo's files fill
 * much of it, with 24 weak stretches spread evenly over it, for the demo of
 * the three phases: most stall and then read on a later try; one in six
 * never reads. */
sim_hdd_profile sim_weak_spinning(void);

/* HDD is the simulated disk. Thread-safe. */
typedef struct sim_hdd sim_hdd;

/* NewHDD makes a simulated spinning disk. A scale of 0 or less is 1. */
sim_hdd *sim_hdd_new(sim_hdd_profile p);
/* NULL-safe; after every user is done. */
void sim_hdd_free(sim_hdd *d);

/* Extents says where the file named key, of size bytes, sits on the disk:
 * out (emptied first) gets its one or two extents in file order, none when
 * size <= 0. Fatal (Go panics) when the file doesn't fit on the disk with
 * 4 KiB to spare. */
void sim_hdd_extents(sim_hdd *d, const char *key, int64_t size, extent_vec *out);

/* ReadAt reads as the simulated disk would: one read at a time, each costing
 * its seek, its rotation and its transfer, and a weak stretch stalling it.
 * As sim_drive's read_at; a read touching a weak stretch that fails returns
 * -1, EIO, after its stall. */
ssize_t sim_hdd_read_at(sim_hdd *d, const char *key, int64_t size, int fd, void *buf, size_t n, int64_t off,
                        qerr *err);

/* Seeks is how many times the head has sought, and how far (bytes) it has
 * gone. Either pointer may be NULL. */
void sim_hdd_seeks(sim_hdd *d, int64_t *seeks, int64_t *travel);

/* Info: sim0, "simulated spinning disk", simulated, Rotational. */
devstat_info sim_hdd_info(sim_hdd *d);
/* The counters so far; never fails, and never waits for the actuator, as a
 * real disk's don't. */
int sim_hdd_stats(sim_hdd *d, devstat_stats *out, qerr *err);
/* The disk as a sim_drive (with extents; release is sim_hdd_free). */
sim_drive sim_hdd_drive(sim_hdd *d);

#endif
