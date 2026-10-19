/* test_sim.c: the simulated solid-state drive: the bridged drive's model
 * (ported from sim_test.go), the model's and the hashes' numbers against the
 * Go version's, and the real-time device (C additions). */
#include "t.h"

#include "sim/internal.h"

#include <fcntl.h>
#include <unistd.h>

/* Go's time.Duration.Seconds, to the same rounding. */
static double secs(int64_t d)
{
	int64_t sec = d / NS_S, nsec = d % NS_S;
	return (double)sec + (double)nsec / 1e9;
}

static double ms(int64_t d) { return (double)d / (double)NS_MS; }

/* On the bridged drive, what a fresh read's time measures depends on how many
 * commands are ahead of it. 32 slow reads of 256 KiB are 128 commands: 96 wait
 * in the host's queue, and a fresh read behind them takes over a second, far
 * past the 50 ms that marks a read slow. 31 slow reads of 64 KiB leave a slot
 * free, and the fresh read takes well under a millisecond. */
TEST(bridged_fresh_waits_only_in_the_host_queue)
{
	sim_profile p = sim_bridged();
	struct {
		const char *name;
		int slow;
		int64_t n;
		int64_t least, at;
	} cases[] = {
	    {"32 slow reads of 256K", 32, 256 << 10, 500 * NS_MS, 0},
	    {"31 slow reads of 64K", 31, 64 << 10, 0, NS_MS},
	};
	for (size_t ci = 0; ci < QC_LEN(cases); ci++) {
		sim_model m;
		sim_model_init(&m);
		for (int i = 0; i < cases[ci].slow; i++)
			sim_model_read(&m, &p, 0, p.slow, cases[ci].n);
		int64_t start = NS_MS;
		int64_t took = sim_model_read(&m, &p, start, p.fast, 64 << 10) - start;
		t_logf("%s: a fresh 64K read behind them takes %.3f ms", cases[ci].name, ms(took));
		if (cases[ci].least > 0 && took < cases[ci].least)
			t_fail(__FILE__, __LINE__, "%s: fresh read took %.3f ms; it should wait in the host's queue",
			       cases[ci].name, ms(took));
		if (cases[ci].at > 0 && took > cases[ci].at)
			t_fail(__FILE__, __LINE__,
			       "%s: fresh read took %.3f ms; with a slot free it should be served at once",
			       cases[ci].name, ms(took));
		sim_model_destroy(&m);
	}
}

/* Old data on the bridged drive comes at about 4 MB/s however many commands
 * are out, and one old command alone still takes over 50 ms. */
TEST(bridged_old_data)
{
	sim_profile p = sim_bridged();
	sim_model m;
	sim_model_init(&m);
	int64_t alone = sim_model_read(&m, &p, 0, p.slow, 64 << 10);
	CHECK(alone > 50 * NS_MS, "one old command alone took %.3f ms; it should read as slow", ms(alone));
	sim_model_destroy(&m);
	sim_model_init(&m);
	int64_t end = 0;
	for (int i = 0; i < 64; i++)
		end = sim_max(end, sim_model_read(&m, &p, 0, p.slow, 64 << 10));
	double rate = (double)(64 * 64 << 10) / secs(end);
	t_logf("64 old commands: %.1f MB/s", rate / 1e6);
	CHECK(rate >= 3e6 && rate <= 4.5e6, "old data at %.1f MB/s; want about 4", rate / 1e6);
	sim_model_destroy(&m);
}

/* The model's numbers, the regions and the unreadable sectors are the Go
 * version's to the nanosecond and the bit (the values were printed by the Go
 * code itself), so a demo or a test sees the same drive in both. */
TEST(model_and_hashes_match_go)
{
	sim_profile b = sim_bridged();
	sim_model m;
	sim_model_init(&m);
	for (int i = 0; i < 32; i++)
		sim_model_read(&m, &b, 0, b.slow, 256 << 10);
	CHECK_INT(sim_model_read(&m, &b, NS_MS, b.fast, 64 << 10), 1589616453);
	sim_model_destroy(&m);

	sim_model_init(&m);
	for (int i = 0; i < 31; i++)
		sim_model_read(&m, &b, 0, b.slow, 64 << 10);
	CHECK_INT(sim_model_read(&m, &b, NS_MS, b.fast, 64 << 10), 1368453);
	sim_model_destroy(&m);

	sim_model_init(&m);
	CHECK_INT(sim_model_read(&m, &b, 0, b.slow, 64 << 10), 76384000);
	sim_model_destroy(&m);

	sim_model_init(&m);
	int64_t e = 0;
	for (int i = 0; i < 64; i++)
		e = sim_max(e, sim_model_read(&m, &b, 0, b.slow, 64 << 10));
	CHECK_INT(e, 1048576000);
	sim_model_destroy(&m);

	sim_profile g = sim_degraded();
	sim_model_init(&m);
	e = 0;
	for (int i = 0; i < 10; i++)
		e = sim_max(e, sim_model_read(&m, &g, i * NS_MS, g.slow, 1 << 20));
	CHECK_INT(e, 1758626666);
	sim_model_destroy(&m);

	/* RegionFor: true is slow, for offsets 0, 32 MiB, ... 224 MiB of a
	 * 256 MiB file. */
	struct {
		const char *key;
		const char *slow; /* one character per offset */
	} regions[] = {
	    {"old/a.bin", "11111111"},
	    {"x/Older/b", "11111111"},
	    {"big.bin", "00000001"},
	    {"y/bold/c", "01000010"},
	};
	for (size_t i = 0; i < QC_LEN(regions); i++) {
		char got[9] = {0};
		for (int k = 0; k < 8; k++) {
			sim_region r = sim_profile_region_for(&g, regions[i].key, 256 << 20, (int64_t)k * (32 << 20));
			got[k] = sim_region_eq(r, g.slow) ? '1' : '0';
		}
		CHECK(strcmp(got, regions[i].slow) == 0, "%s: regions %s, want %s", regions[i].key, got,
		      regions[i].slow);
	}

	sim_profile f = sim_failing();
	int64_t want[] = {10315, 13720, 17989, 19242, 22494, 54431, 58696};
	size_t n = 0;
	for (int64_t i = 0; i < 60000; i++) {
		if (sim_profile_bad_sector(&f, "old/x.bin", 1 << 30, i)) {
			CHECK(n < QC_LEN(want) && want[n] == i, "bad sector %lld unexpected", (long long)i);
			n++;
		}
	}
	CHECK_INT(n, QC_LEN(want));
	/* A fresh file's sectors are never bad: only slow regions have them. */
	for (int64_t i = 0; i < 60000; i++)
		REQUIRE(!sim_profile_bad_sector(&f, "new/x.bin", 1 << 20, i), "a fast region has a bad sector");
}

/* --- the real-time device (C additions) --------------------------------- */

/* A file of n bytes, each its offset's low byte; open for reading. */
static int data_file(const char *name, size_t n)
{
	char *path = path_join(t_tmpdir(), name);
	unsigned char *b = xmalloc(n);
	for (size_t i = 0; i < n; i++)
		b[i] = (unsigned char)i;
	t_write_file(path, b, n);
	free(b);
	int fd = open(path, O_RDONLY);
	REQUIRE(fd >= 0, "open: %s", strerror(errno));
	free(path);
	return fd;
}

/* A slow read of 64 KiB takes the model's time, really: 2 ms of overhead
 * plus 64 KiB at 0.6 MB/s, about 111 ms; a fresh one well under that. The
 * bytes are the file's, and the counters count it. */
TEST(device_read_takes_the_models_time)
{
	int fd = data_file("f.bin", 256 << 10);
	sim_device *d = sim_device_new(sim_degraded());
	unsigned char buf[64 << 10];
	qerr err = {0};

	int64_t want = 2 * NS_MS + sim_secs((double)sizeof buf / 0.6e6);
	int64_t t0 = mono_ns();
	ssize_t got = sim_device_read_at(d, "old/f.bin", 256 << 10, fd, buf, sizeof buf, 4096, &err);
	int64_t took = mono_ns() - t0;
	CHECK_INT(got, sizeof buf);
	CHECK(buf[0] == 0 && buf[1] == 1 && buf[255] == 255, "the bytes aren't the file's");
	t_logf("a slow 64K read took %.1f ms (model %.1f)", ms(took), ms(want));
	CHECK(took >= want - NS_MS, "slow read took %.1f ms, under the model's %.1f", ms(took), ms(want));
	CHECK(took < want + 150 * NS_MS, "slow read took %.1f ms, far past the model's %.1f", ms(took), ms(want));

	devstat_stats s;
	CHECK_INT(sim_device_stats(d, &s, NULL), 0);
	CHECK_INT(s.read_bytes, sizeof buf);
	CHECK_INT(s.read_ops, 1);
	CHECK(s.read_time >= want - NS_MS && s.read_time <= took, "read time %lld", (long long)s.read_time);

	t0 = mono_ns();
	got = sim_device_read_at(d, "new/f.bin", 256 << 10, fd, buf, sizeof buf, 0, &err);
	took = mono_ns() - t0;
	CHECK_INT(got, sizeof buf);
	CHECK(took < 50 * NS_MS, "a fresh 64K read took %.1f ms", ms(took));

	/* Past the end: what's there, then nothing. */
	got = sim_device_read_at(d, "new/f.bin", 256 << 10, fd, buf, sizeof buf, (256 << 10) - 100, &err);
	CHECK_INT(got, 100);
	got = sim_device_read_at(d, "new/f.bin", 256 << 10, fd, buf, sizeof buf, 256 << 10, &err);
	CHECK_INT(got, 0);
	sim_device_free(d);
	close(fd);
}

typedef struct {
	sim_device *d;
	int fd;
	ssize_t got;
} par_read;

static void *read_slow(void *arg)
{
	par_read *r = arg;
	unsigned char buf[64 << 10];
	r->got = sim_device_read_at(r->d, "old/f.bin", 1 << 20, r->fd, buf, sizeof buf, 0, NULL);
	return NULL;
}

/* Reads in flight overlap: four slow 64 KiB reads at once take about as long
 * as one (each is held to 0.6 MB/s; together they're under the drive's
 * 8 MB/s), not four times as long. */
TEST(device_reads_overlap)
{
	int fd = data_file("f.bin", 1 << 20);
	sim_device *d = sim_device_new(sim_degraded());
	par_read r[4];
	pthread_t th[4];
	int64_t t0 = mono_ns();
	for (int i = 0; i < 4; i++) {
		r[i] = (par_read){d, fd, 0};
		th[i] = thread_start(read_slow, &r[i]);
	}
	for (int i = 0; i < 4; i++)
		pthread_join(th[i], NULL);
	int64_t took = mono_ns() - t0;
	for (int i = 0; i < 4; i++)
		CHECK_INT(r[i].got, 64 << 10);
	t_logf("four slow reads at once took %.1f ms", ms(took));
	CHECK(took >= 110 * NS_MS && took < 300 * NS_MS, "four slow reads took %.1f ms; want about 111", ms(took));
	devstat_stats s;
	sim_device_stats(d, &s, NULL);
	CHECK_INT(s.read_ops, 4);
	CHECK_INT(s.read_bytes, 4 << 16);
	sim_device_free(d);
	close(fd);
}

/* A read that touches an unreadable sector takes fail_delay and fails with
 * EIO, counted as an error; the sectors around it read. */
TEST(device_bad_sector_fails)
{
	int fd = data_file("x.bin", 64 << 10);
	sim_device *d = sim_device_new(sim_failing());
	unsigned char buf[8192];
	qerr err = {0};
	int64_t t0 = mono_ns();
	/* Sector 10315 of old/x.bin is bad (model_and_hashes_match_go); this read
	 * covers 10314 and 10315. */
	ssize_t got = sim_device_read_at(d, "old/x.bin", 1 << 30, fd, buf, sizeof buf, 10314LL * 4096, &err);
	int64_t took = mono_ns() - t0;
	CHECK_INT(got, -1);
	CHECK_INT(err.code, EIO);
	CHECK_STR(err.msg, "input/output error");
	CHECK(took >= 200 * NS_MS && took < 400 * NS_MS, "the failing read took %.1f ms, want 200", ms(took));
	devstat_stats s;
	sim_device_stats(d, &s, NULL);
	CHECK_INT(s.read_errors, 1);
	CHECK_INT(s.read_ops, 0);
	/* Sector 10314 alone reads (the file is short: no bytes, no error). */
	got = sim_device_read_at(d, "old/x.bin", 1 << 30, fd, buf, 4096, 10314LL * 4096, &err);
	CHECK_INT(got, 0);
	sim_device_free(d);
	close(fd);
}

/* The device as a drive: its info, its counters through the devstat
 * source, no map, and release frees it. */
TEST(device_drive_interface)
{
	sim_device *d = sim_device_new(sim_bridged());
	sim_drive dr = sim_device_drive(d);
	CHECK(sim_drive_ok(&dr));
	CHECK(!sim_drive_mapper(&dr, NULL), "a solid-state drive doesn't map files");
	devstat_source src = sim_drive_source(&dr);
	CHECK(devstat_source_ok(&src));
	CHECK(src.close == NULL, "closing the source must not free the drive");
	devstat_info i = devstat_source_info(&src);
	CHECK_STR(i.name, "sim0");
	CHECK_STR(i.model, "simulated degraded SSD");
	CHECK_STR(i.interconnect, "simulated");
	CHECK_STR(i.medium, "Solid State");
	CHECK_INT(i.max_read, 64 << 10);
	CHECK(i.simulated);

	int fd = data_file("f.bin", 256 << 10);
	unsigned char buf[256 << 10];
	CHECK_INT(sim_drive_read_at(&dr, "new/f.bin", sizeof buf, fd, buf, sizeof buf, 0, NULL), sizeof buf);
	devstat_stats s;
	CHECK_INT(devstat_source_stats(&src, &s, NULL), 0);
	CHECK_INT(s.read_ops, 4); /* cut into 64 KiB commands */
	CHECK_INT(s.read_bytes, sizeof buf);
	close(fd);
	devstat_source_close(&src); /* does nothing to the drive */
	sim_drive_release(&dr);
	CHECK(!sim_drive_ok(&dr));
	sim_drive_release(&dr); /* the zeroed copy again: harmless */

	sim_profile p = sim_bridged();
	p.unpublished = true;
	d = sim_device_new(p);
	CHECK_INT(sim_device_info(d).max_read, 0);
	sim_device_free(d);
	sim_device_free(NULL);

	sim_drive nil = {0};
	CHECK(!sim_drive_ok(&nil));
	CHECK(!sim_drive_mapper(&nil, NULL));
}
