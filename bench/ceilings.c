/* ceilings.c: what "the hardware can do", measured (qclone v8 Behavior 6),
 * and the acceptance tests that are judged against it (T1, T3, T4, T5).
 *
 *   ceilings DIR [--files N] [--size BYTES] [--workers W] [--hash goldilocks|toeplitz]
 *                [--qclone PATH] [--no-scan]
 *
 * DIR is a scratch folder on the disk to measure (the internal SSD); the
 * harness keeps its file set in DIR/qclone-ceilings/, made once (random
 * bytes, sizes not multiples of the read size) and reused while it matches.
 * Then, every measurement on uncached reads (each file's cached pages are
 * evicted first with msync(MS_INVALIDATE), since F_NOCACHE alone serves
 * pages already in memory):
 *
 *   read ceiling  the file set read front to back with no chunking or
 *                 hashing (bytes discarded), at 8 to 128 reads in flight;
 *                 the best rate, and R, the reads in flight that gave it
 *   CPU ceiling   the same bytes chunked and named from memory by W workers
 *   the scan      qclone --scan of the file set: its rate, its CPU use, its
 *                 resident memory, its stalls (from the log's records)
 *
 * and the verdicts: T3 (the scan at least 90% of the lower ceiling), T4
 * (when the CPU ceiling is the lower, at least 750% CPU and every
 * performance core busy), T5 (resident memory within the bound the scan
 * printed), T1 (no stall records, every file read). Numbers only: no path
 * is printed but DIR's own. */
#include "base/base.h"
#include "ssdread/ssdread.h"

#include "blake3.h"
#include "qachunk.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/processor_info.h>
#endif

static double secs(int64_t ns) { return (double)ns / 1e9; }

/* --- the file set -------------------------------------------------------- */

typedef struct {
	char path[1024];
	uint64_t size;
} cfile;

static int64_t evict(const char *path, uint64_t size)
{
	int fd = open(path, O_RDWR);
	if (fd < 0)
		return -1;
	if (size > 0) {
		void *m = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
		if (m != MAP_FAILED) {
			msync(m, size, MS_INVALIDATE);
			munmap(m, size);
		}
	}
	close(fd);
	return 0;
}

static void evict_all(cfile *f, int n)
{
	for (int i = 0; i < n; i++)
		evict(f[i].path, f[i].size);
}

static cfile *make_set(const char *dir, int n, uint64_t size, uint64_t *total)
{
	char *set = path_join(dir, "qclone-ceilings");
	mkdir(set, 0755);
	cfile *f = xcalloc((size_t)n, sizeof *f);
	size_t bufn = 4 << 20;
	uint8_t *buf = xmalloc(bufn);
	uint64_t x = 0x243F6A8885A308D3ULL;
	*total = 0;
	int made = 0;
	for (int i = 0; i < n; i++) {
		/* sizes vary a little and are never a multiple of the read size */
		uint64_t sz = size + (uint64_t)(i % 97) * 4099 + 1;
		snprintf(f[i].path, sizeof f[i].path, "%s/c%05d.bin", set, i);
		f[i].size = sz;
		*total += sz;
		struct stat st;
		if (stat(f[i].path, &st) == 0 && (uint64_t)st.st_size == sz)
			continue;
		int fd = open(f[i].path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (fd < 0)
			qc_fatal("can't create a file in the set: %s", strerror(errno));
		fcntl(fd, F_NOCACHE, 1);
		for (uint64_t off = 0; off < sz;) {
			size_t m = (size_t)QC_MIN((uint64_t)bufn, sz - off);
			for (size_t k = 0; k < m; k += 8) {
				x ^= x << 13;
				x ^= x >> 7;
				x ^= x << 17;
				memcpy(buf + k, &x, QC_MIN((size_t)8, m - k));
			}
			if (write_all(fd, buf, m) != 0)
				qc_fatal("can't write the set: %s", strerror(errno));
			off += m;
		}
		close(fd);
		made++;
	}
	if (made)
		printf("made %d of %d files\n", made, n);
	free(buf);
	free(set);
	return f;
}

/* --- the read ceiling ------------------------------------------------------- */

static int c_open(void *ctx, void *file, qerr *err)
{
	(void)ctx;
	int fd = open(((cfile *)file)->path, O_RDONLY);
	if (fd < 0)
		return qerr_sys(err, errno, "open", "a set file");
	fcntl(fd, F_NOCACHE, 1);
	return fd;
}

static bool c_discard(void *ctx, void *file, const uint8_t *b, size_t n, uint64_t off)
{
	(void)ctx, (void)file, (void)b, (void)n, (void)off;
	return true;
}

static atomic_int stalls_seen;
static void c_stall(void *ctx, void *file, const char *name, const char *rec)
{
	(void)ctx, (void)file, (void)name, (void)rec;
	atomic_fetch_add(&stalls_seen, 1);
}

static double read_pass(cfile *f, int n, uint64_t total, int r, int workers)
{
	evict_all(f, n);
	ssdread_opts o = {0};
	o.open = c_open;
	o.consume = c_discard;
	o.stall = c_stall;
	o.workers = workers;
	o.target = r;
	o.max_target = r;
	ssdread *rd = ssdread_new(&o);
	int64_t t0 = mono_ns();
	for (int i = 0; i < n; i++)
		ssdread_push(rd, &f[i], f[i].size);
	ssdread_close_queue(rd);
	ssdread_wait(rd);
	double rate = (double)total / secs(mono_ns() - t0);
	ssdread_free(rd);
	return rate;
}

/* --- the CPU ceiling ------------------------------------------------------ */

typedef struct {
	const qac_key *k;
	const uint8_t *data;
	size_t n;
	int64_t ns;
	uint64_t chunks;
} cpu_job;

static void *cpu_worker(void *arg)
{
	cpu_job *j = arg;
	thread_qos_user_initiated();
	qac_params p = qac_params_default();
	qac_chunker c;
	qac_chunker_init(&c, j->k, &p);
	blake3_hasher h;
	blake3_hasher_init(&h);
	uint8_t name[32];
	int64_t t0 = mono_ns();
	/* in 512 KiB pieces, as the reader hands them over: chunk and name */
	size_t piece = 512 << 10;
	for (size_t off = 0; off < j->n; off += piece) {
		size_t m = QC_MIN(piece, j->n - off);
		const uint8_t *b = j->data + off;
		size_t at = 0;
		while (at < m) {
			int how;
			ptrdiff_t r = qac_next(&c, b + at, m - at, &how);
			size_t take = r < 0 ? m - at : (size_t)r;
			blake3_hasher_update(&h, b + at, take);
			at += take;
			if (r >= 0) {
				blake3_hasher_finalize(&h, name, 32);
				blake3_hasher_init(&h);
				j->chunks++;
			}
		}
	}
	j->ns = mono_ns() - t0;
	return NULL;
}

static double cpu_ceiling(cfile *f, int n, int workers, qac_hash hash, size_t per_worker)
{
	uint8_t key[QAC_KEY_BYTES];
	qac_random_key(key);
	qac_key *k = qac_key_new(hash, key, QAC_KERNEL_AUTO);
	cpu_job *jobs = xcalloc((size_t)workers, sizeof *jobs);
	pthread_t *t = xcalloc((size_t)workers, sizeof *t);
	for (int w = 0; w < workers; w++) {
		uint8_t *d = xmalloc(per_worker);
		/* each worker its own bytes, from the set's files */
		size_t got = 0;
		for (int i = w; got < per_worker && i < n + w * 1000; i += workers) {
			int fd = open(f[i % n].path, O_RDONLY);
			ssize_t r = pread_full(fd, d + got, per_worker - got, 0);
			close(fd);
			if (r > 0)
				got += (size_t)r;
		}
		jobs[w] = (cpu_job){k, d, got, 0, 0};
	}
	int64_t t0 = mono_ns();
	for (int w = 0; w < workers; w++)
		t[w] = thread_start(cpu_worker, &jobs[w]);
	uint64_t bytes = 0;
	for (int w = 0; w < workers; w++) {
		pthread_join(t[w], NULL);
		bytes += jobs[w].n;
	}
	double rate = (double)bytes / secs(mono_ns() - t0);
	for (int w = 0; w < workers; w++)
		free((void *)jobs[w].data);
	free(jobs);
	free(t);
	qac_key_free(k);
	return rate;
}

/* --- per-core busy time, for T4 ------------------------------------------- */

typedef struct {
	int n;
	uint64_t busy[64], total[64];
} cores;

static void cores_now(cores *c)
{
	memset(c, 0, sizeof *c);
#if defined(__APPLE__)
	natural_t ncpu = 0;
	processor_info_array_t info;
	mach_msg_type_number_t ninfo;
	if (host_processor_info(mach_host_self(), PROCESSOR_CPU_LOAD_INFO, &ncpu, &info, &ninfo) != KERN_SUCCESS)
		return;
	c->n = (int)QC_MIN(ncpu, (natural_t)64);
	for (int i = 0; i < c->n; i++) {
		unsigned *t = (unsigned *)&info[i * CPU_STATE_MAX];
		c->busy[i] = (uint64_t)t[CPU_STATE_USER] + t[CPU_STATE_SYSTEM] + t[CPU_STATE_NICE];
		c->total[i] = c->busy[i] + t[CPU_STATE_IDLE];
	}
	vm_deallocate(mach_task_self(), (vm_address_t)info, ninfo * sizeof(int));
#endif
}

/* --- the scan ------------------------------------------------------------------ */

typedef struct {
	double rate, cpu_pct;
	int64_t maxrss;
	int status;
	int busy_cores; /* cores more than 90% busy over the run */
	double core_busy[64];
	int ncores;
} scan_result;

static scan_result run_scan(const char *qclone, const char *setdir, uint64_t total, const char *errfile)
{
	scan_result r = {0};
	cores a, b;
	cores_now(&a);
	int64_t t0 = mono_ns();
	pid_t pid = fork();
	if (pid == 0) {
		int nul = open("/dev/null", O_RDWR);
		dup2(nul, 0);
		dup2(nul, 1);
		execl(qclone, qclone, "--scan", "--ignore-noatime", "--errors", errfile, setdir, (char *)NULL);
		_exit(127);
	}
	int st = 0;
	struct rusage ru;
	while (wait4(pid, &st, 0, &ru) < 0 && errno == EINTR) {
	}
	int64_t wall = mono_ns() - t0;
	cores_now(&b);
	r.status = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
	r.rate = (double)total / secs(wall);
	double cpu = (double)ru.ru_utime.tv_sec + ru.ru_utime.tv_usec / 1e6 + (double)ru.ru_stime.tv_sec +
	             ru.ru_stime.tv_usec / 1e6;
	r.cpu_pct = 100.0 * cpu / secs(wall);
#if defined(__APPLE__)
	r.maxrss = ru.ru_maxrss; /* bytes on macOS */
#else
	r.maxrss = ru.ru_maxrss * 1024;
#endif
	r.ncores = a.n;
	for (int i = 0; i < a.n; i++) {
		uint64_t tb = b.total[i] - a.total[i], bb = b.busy[i] - a.busy[i];
		r.core_busy[i] = tb ? (double)bb / (double)tb : 0;
		if (r.core_busy[i] > 0.9)
			r.busy_cores++;
	}
	return r;
}

static int count_stalls(const char *errfile, int64_t *bound)
{
	FILE *f = fopen(errfile, "r");
	if (!f)
		return 0;
	char line[4096];
	int stalls = 0;
	*bound = 0;
	while (fgets(line, sizeof line, f)) {

		if (strstr(line, "stall: "))
			stalls++;
		char *b = strstr(line, "resident memory bound ");
		if (b)
			*bound = strtoll(b + strlen("resident memory bound "), NULL, 10);
	}
	fclose(f);
	return stalls;
}

int main(int argc, char **argv)
{
	const char *dir = NULL, *qclone = "build/qclone";
	int nfiles = 2000, workers = ssdread_pcores();
	uint64_t size = 3 << 20;
	qac_hash hash = QAC_GOLDILOCKS;
	bool scan = true;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--files") && i + 1 < argc)
			nfiles = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--size") && i + 1 < argc)
			size = strtoull(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--workers") && i + 1 < argc)
			workers = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--hash") && i + 1 < argc)
			hash = !strcmp(argv[++i], "toeplitz") ? QAC_TOEPLITZ : QAC_GOLDILOCKS;
		else if (!strcmp(argv[i], "--qclone") && i + 1 < argc)
			qclone = argv[++i];
		else if (!strcmp(argv[i], "--no-scan"))
			scan = false;
		else if (argv[i][0] != '-')
			dir = argv[i];
		else {
			fprintf(stderr, "usage: ceilings DIR [--files N] [--size BYTES] [--workers W] "
			                "[--hash goldilocks|toeplitz] [--qclone PATH] [--no-scan]\n");
			return 2;
		}
	}
	if (!dir) {
		fprintf(stderr, "usage: ceilings DIR [...]\n");
		return 2;
	}
	uint64_t total;
	printf("qclone v8 ceilings: %d files of about %.1f MB in %s/qclone-ceilings, %d workers, %s\n", nfiles,
	       (double)size / 1e6, dir, workers, qac_hash_name(hash));
	cfile *f = make_set(dir, nfiles, size, &total);
	printf("set: %.2f GB\n", (double)total / 1e9);

	double best = 0;
	int best_r = 0;
	int rs[] = {8, 16, 32, 64, 128};
	for (size_t i = 0; i < QC_LEN(rs); i++) {
		double r = read_pass(f, nfiles, total, rs[i], workers);
		printf("read, no chunking, %3d in flight: %6.2f GB/s\n", rs[i], r / 1e9);
		if (r > best) {
			best = r;
			best_r = rs[i];
		}
	}
	printf("read ceiling: %.2f GB/s at R = %d\n", best / 1e9, best_r);

	double cpu = cpu_ceiling(f, nfiles, workers, hash, (size_t)QC_MIN(total / (uint64_t)workers, (uint64_t)1 << 30));
	printf("CPU ceiling: %.2f GB/s (%d workers, chunking and naming from memory)\n", cpu / 1e9, workers);
	double lower = QC_MIN(best, cpu);
	printf("lower ceiling: %.2f GB/s (%s)\n", lower / 1e9, cpu < best ? "CPU" : "read");
	if (!scan)
		return 0;

	char errfile[1200];
	snprintf(errfile, sizeof errfile, "%s/qclone-ceilings-errors.txt", dir);
	unlink(errfile);
	evict_all(f, nfiles);
	char *setdir = path_join(dir, "qclone-ceilings");
	scan_result sr = run_scan(qclone, setdir, total, errfile);
	int64_t bound = 0;
	int stalls = count_stalls(errfile, &bound);
	printf("scan: exit %d, %.2f GB/s, %.0f%% CPU, max resident %.0f MB, %d stall records\n", sr.status,
	       sr.rate / 1e9, sr.cpu_pct, (double)sr.maxrss / 1e6, stalls);
	printf("cores busy over the scan:");
	for (int i = 0; i < sr.ncores; i++)
		printf(" %.0f%%", 100 * sr.core_busy[i]);
	printf("\n");
	int pass = 0, fail = 0;
#define VERDICT(ok, ...)                                                       \
	do {                                                                       \
		printf("%s ", (ok) ? "PASS" : "FAIL");                                 \
		printf(__VA_ARGS__);                                                   \
		printf("\n");                                                          \
		(ok) ? pass++ : fail++;                                                \
	} while (0)
	VERDICT(sr.status == 0 && stalls == 0, "T1: exit %d, %d stalls", sr.status, stalls);
	VERDICT(sr.rate >= 0.9 * lower, "T3: scan %.2f GB/s is %.0f%% of the lower ceiling (bar 90%%)", sr.rate / 1e9,
	        100 * sr.rate / lower);
	if (cpu < best)
		VERDICT(sr.cpu_pct >= 750 && sr.busy_cores >= 8, "T4: %.0f%% CPU (bar 750%%), %d cores over 90%% busy (bar 8)",
		        sr.cpu_pct, sr.busy_cores);
	else
		printf("T4: not judged (the read ceiling is the lower)\n");
	if (bound > 0)
		VERDICT(sr.maxrss <= bound, "T5: max resident %.0f MB, bound %.0f MB", (double)sr.maxrss / 1e6,
		        (double)bound / 1e6);
	else
		printf("T5: not judged (no bound in the log)\n");
	printf("%d passed, %d failed\n", pass, fail);
	free(setdir);
	free(f);
	return fail ? 1 : 0;
}
