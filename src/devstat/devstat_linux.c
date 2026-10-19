/* devstat_linux.c: a disk's counters from /sys/block. */
#if defined(__linux__)

#include "devstat.h"

#include <ctype.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

/* sys_disk reads a disk's counters from /sys/block/<disk>/stat, the same
 * shape as IOKit's statistics (spec v6.2 5.16): reads, merged reads, sectors
 * read, ms reading, writes, merged writes, sectors written, ms writing, ...
 * Linux keeps no error or retry counts there. */
typedef struct {
	char *stat;
	devstat_info info;
} sys_disk;

/* read_file reads a small file whole (NUL-terminated); NULL with errno set
 * if it can't. */
static char *read_file(const char *path)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return NULL;
	sbuf b = {0};
	char buf[4096];
	for (;;) {
		ssize_t r = read(fd, buf, sizeof buf);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			int e = errno;
			close(fd);
			sb_free(&b);
			errno = e;
			return NULL;
		}
		if (r == 0)
			break;
		sb_addn(&b, buf, (size_t)r);
	}
	close(fd);
	return sb_take(&b);
}

/* read_trimmed is the file disk/name with white space trimmed, into out; ""
 * if it can't be read. */
static void read_trimmed(const char *disk, const char *name, char *out, size_t n)
{
	char *p = path_join(disk, name);
	char *s = read_file(p);
	free(p);
	out[0] = 0;
	if (s == NULL)
		return;
	char *a = s, *z = s + strlen(s);
	while (a < z && isspace((unsigned char)*a))
		a++;
	while (z > a && isspace((unsigned char)z[-1]))
		z--;
	*z = 0;
	snprintf(out, n, "%s", a);
	free(s);
}

static devstat_info sys_info(void *ctx) { return ((sys_disk *)ctx)->info; }

/* field parses a decimal counter as Go's strconv.ParseUint: 0 when it isn't one. */
static uint64_t field(const char *s, size_t n)
{
	uint64_t v = 0;
	for (size_t i = 0; i < n; i++) {
		if (s[i] < '0' || s[i] > '9')
			return 0;
		uint64_t d = (uint64_t)(s[i] - '0');
		if (v > (UINT64_MAX - d) / 10)
			return UINT64_MAX; /* out of range: ParseUint gives the maximum */
		v = v * 10 + d;
	}
	return n ? v : 0;
}

static int sys_stats(void *ctx, devstat_stats *out, qerr *err)
{
	sys_disk *d = ctx;
	char *b = read_file(d->stat);
	if (b == NULL)
		return qerr_sys(err, errno, "open", d->stat);
	/* bytes.Fields: the first eight white-space-separated fields */
	uint64_t f[8];
	int nf = 0;
	char *p = b;
	while (nf < 8) {
		while (*p && isspace((unsigned char)*p))
			p++;
		if (*p == 0)
			break;
		char *q = p;
		while (*q && !isspace((unsigned char)*q))
			q++;
		f[nf++] = field(p, (size_t)(q - p));
		p = q;
	}
	free(b);
	if (nf < 8)
		return qerr_set(err, 0, "%s: unexpected stat", d->info.name);
	devstat_stats st = {
	    .read_ops = f[0], .read_bytes = f[2] * 512, .read_time = (int64_t)f[3] * NS_MS,
	    .write_ops = f[4], .write_bytes = f[6] * 512, .write_time = (int64_t)f[7] * NS_MS,
	};
	*out = st;
	return 0;
}

static void sys_close(void *ctx)
{
	sys_disk *d = ctx;
	if (d == NULL)
		return;
	free(d->stat);
	free(d);
}

/* devstat_for_path finds the whole disk under path, from its device number,
 * through /sys/dev/block. It reads only that disk's counters. */
int devstat_for_path(const char *path, devstat_source *out, qerr *err)
{
	struct stat st;
	if (stat(path, &st) != 0)
		return ({ char et_[128]; qerr_set(err, errno, "%s", errno_text(errno, et_)); });
	uint64_t dev = (uint64_t)st.st_dev;
	uint64_t major = ((dev >> 8) & 0xfff) | ((dev >> 32) & ~(uint64_t)0xfff);
	uint64_t minor = (dev & 0xff) | ((dev >> 12) & ~(uint64_t)0xff);
	if (major == 0)
		return qerr_set(err, 0, "not on a block device (device %llu:%llu)", (unsigned long long)major,
		                (unsigned long long)minor);
	char link[64], real[PATH_MAX];
	snprintf(link, sizeof link, "/sys/dev/block/%llu:%llu", (unsigned long long)major, (unsigned long long)minor);
	if (realpath(link, real) == NULL)
		return qerr_sys(err, errno, "lstat", link);
	char *disk = xstrdup(real);
	char *part = path_join(real, "partition");
	struct stat pst;
	if (stat(part, &pst) == 0) {
		free(disk);
		disk = path_dir(real); /* a partition: its disk is the folder above */
	}
	free(part);
	sys_disk *d = xcalloc(1, sizeof *d);
	d->stat = path_join(disk, "stat");
	char *base = path_base(disk);
	snprintf(d->info.name, sizeof d->info.name, "%s", base);
	free(base);
	read_trimmed(disk, "device/model", d->info.model, sizeof d->info.model);
	/* The rotational bit is the driver's opinion, not a measurement: USB
	 * bridges and some RAID controllers say 1 for everything (hence
	 * --medium-src and --medium-dst). */
	char rot[16];
	read_trimmed(disk, "queue/rotational", rot, sizeof rot);
	if (strcmp(rot, "1") == 0)
		snprintf(d->info.medium, sizeof d->info.medium, "Rotational");
	else if (strcmp(rot, "0") == 0)
		snprintf(d->info.medium, sizeof d->info.medium, "Solid State");
	char kb[32];
	read_trimmed(disk, "queue/max_sectors_kb", kb, sizeof kb);
	char *end = NULL;
	errno = 0;
	long long k = strtoll(kb, &end, 10);
	if (kb[0] != 0 && *end == 0 && errno == 0 && k > 0)
		d->info.max_read = (int64_t)k << 10;
	free(disk);
	devstat_stats probe;
	if (sys_stats(d, &probe, err) != 0) {
		sys_close(d);
		return -1;
	}
	*out = (devstat_source){.ctx = d, .info = sys_info, .stats = sys_stats, .close = sys_close};
	return 0;
}

#endif
