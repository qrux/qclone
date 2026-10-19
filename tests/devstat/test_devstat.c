/* test_devstat.c: the internal disk's real counters, and turning two samples
 * into rates. */
#include "t.h"

#include "devstat/devstat.h"

#include <fcntl.h>
#include <unistd.h>

QC_UNUSED static void log_stats(const char *what, const devstat_stats *s)
{
	t_logf("%s: read %llu B in %llu ops (%lld ns), wrote %llu B in %llu ops (%lld ns)", what,
	       (unsigned long long)s->read_bytes, (unsigned long long)s->read_ops, (long long)s->read_time,
	       (unsigned long long)s->write_bytes, (unsigned long long)s->write_ops, (long long)s->write_time);
}

/* Reads the counters of the internal disk that holds the test's temp folder. */
TEST(for_path_internal_disk)
{
#if !defined(__APPLE__)
	SKIP("macOS only");
#else
	const char *dir = t_tmpdir();
	devstat_source src = {0};
	qerr err = {0};
	REQUIRE(devstat_for_path(dir, &src, &err) == 0, "devstat_for_path: %s", err.msg);
	REQUIRE(devstat_source_ok(&src));
	devstat_info info = devstat_source_info(&src);
	t_logf("disk {Name:%s Model:%s Interconnect:%s Medium:%s MaxRead:%lld Simulated:%d}", info.name, info.model,
	       info.interconnect, info.medium, (long long)info.max_read, info.simulated);
	if (!str_has_prefix(info.name, "disk")) {
		devstat_source_close(&src);
		REQUIRE(false, "whole-disk name \"%s\"", info.name);
	}
	if (info.max_read != 0 && (info.max_read < 4096 || info.max_read % 512 != 0)) {
		devstat_source_close(&src);
		REQUIRE(false, "largest read %lld bytes: not a whole number of blocks", (long long)info.max_read);
	}
	devstat_stats a, b;
	REQUIRE(devstat_source_stats(&src, &a, &err) == 0, "%s", err.msg);
	/* Make some I/O so the counters move. */
	char *p = path_join(dir, "io");
	int fd = open(p, O_CREAT | O_WRONLY | O_TRUNC, 0644);
	free(p);
	if (fd >= 0) {
		char *buf = xcalloc(1, 1 << 20);
		CHECK(write_all(fd, buf, 1 << 20) == 0);
		fsync(fd);
		close(fd);
		free(buf);
	}
	sleep_ns(50 * NS_MS);
	REQUIRE(devstat_source_stats(&src, &b, &err) == 0, "%s", err.msg);
	devstat_source_close(&src);
	CHECK(!devstat_source_ok(&src), "closed source still polls");
	if (b.read_bytes < a.read_bytes || b.write_bytes < a.write_bytes || b.read_ops < a.read_ops) {
		log_stats("first", &a);
		log_stats("then", &b);
		REQUIRE(false, "counters went backward");
	}
	if (a.read_ops == 0) {
		log_stats("first", &a);
		REQUIRE(false, "no reads recorded on the boot disk");
	}
#endif
}

TEST(diff)
{
	devstat_stats a = {.read_bytes = 0, .read_ops = 0, .read_time = 0};
	devstat_stats b = {.read_bytes = 100000000, .read_ops = 100, .read_time = 4 * NS_S, .read_retries = 3};
	devstat_rates r = devstat_diff(a, b, 2 * NS_S);
	CHECK(r.read_bps == 50e6 && r.read_iops == 50 && r.read_latency == 40 * NS_MS && r.queue_depth == 2 &&
	          r.retries == 3,
	      "diff = {ReadBps:%g ReadIOPS:%g ReadLatency:%lld QueueDepth:%g Retries:%llu}", r.read_bps, r.read_iops,
	      (long long)r.read_latency, r.queue_depth, (unsigned long long)r.retries);
	r = devstat_diff(b, a, NS_S);
	CHECK(r.read_bps == 0, "counter reset should read as zero, got ReadBps %g", r.read_bps);
}
