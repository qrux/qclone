/* mkdemo writes the demo tree that `make demo` copies with
 * `qclone --simulate degraded`: old photos (whose names put them in the
 * simulated drive's slow, heavily error-corrected regions), two big videos
 * with slow stretches inside them, and many small recent files.
 *
 * usage: mkdemo DIR
 *
 * Files that already exist with the right size are left alone. */
#include "base/base.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
	const char *dir;
	const char *name; /* a printf format for the file's number */
	int count;
	int64_t size;
} set;

static const set demo[] = {
    {"old-photos-2014", "IMG_%04d.JPG", 60, 1500000},
    {"video", "clip-%d.mov", 2, 384LL << 20},
    {"recent", "note-%03d.txt", 300, 256000},
};

/* mkdir_all is Go's os.MkdirAll: every missing folder on the way, 0755. */
static int mkdir_all(const char *path)
{
	struct stat st;
	if (stat(path, &st) == 0)
		return S_ISDIR(st.st_mode) ? 0 : (errno = ENOTDIR, -1);
	char *parent = path_dir(path);
	int r = strcmp(parent, path) != 0 ? mkdir_all(parent) : 0;
	free(parent);
	if (r != 0)
		return -1;
	if (mkdir(path, 0755) != 0 && errno != EEXIST)
		return -1;
	return 0;
}

/* rng is xoshiro256**, seeded from the 32 bytes Go's version gave ChaCha8
 * (the file's number, twice over, and the low byte of its size) through
 * splitmix64. The bytes differ from Go's; only their being random-looking
 * matters. */
typedef struct {
	uint64_t s[4];
} rng;

static uint64_t splitmix(uint64_t *x)
{
	uint64_t z = (*x += 0x9e3779b97f4a7c15ULL);
	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
	z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
	return z ^ (z >> 31);
}

static uint64_t rotl(uint64_t x, int k) { return (x << k) | (x >> (64 - k)); }

static uint64_t next(rng *r)
{
	uint64_t *s = r->s, out = rotl(s[1] * 5, 7) * 9, t = s[1] << 17;
	s[2] ^= s[0];
	s[3] ^= s[1];
	s[1] ^= s[2];
	s[0] ^= s[3];
	s[2] ^= t;
	s[3] = rotl(s[3], 45);
	return out;
}

static int write_file(const char *path, int64_t size, uint64_t seed, qerr *err)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
	if (fd < 0)
		return qerr_sys(err, errno, "open", path);
	uint64_t x = (seed & 0xff) | ((seed >> 8 & 0xff) << 8) | ((uint64_t)(size & 0xff) << 16);
	rng r;
	for (int i = 0; i < 4; i++)
		r.s[i] = splitmix(&x);
	size_t cap = 1 << 20;
	uint8_t *buf = xmalloc(cap);
	for (int64_t left = size; left > 0;) {
		size_t n = left < (int64_t)cap ? (size_t)left : cap;
		for (size_t i = 0; i < n; i += 8) {
			uint64_t v = next(&r);
			for (size_t k = 0; k < 8 && i + k < n; k++)
				buf[i + k] = (uint8_t)(v >> (8 * k));
		}
		if (write_all(fd, buf, n) != 0) {
			qerr_sys(err, errno, "write", path);
			free(buf);
			close(fd);
			return -1;
		}
		left -= (int64_t)n;
	}
	free(buf);
	if (close(fd) != 0)
		return qerr_sys(err, errno, "close", path);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc != 2) {
		fprintf(stderr, "usage: mkdemo DIR\n");
		return 2;
	}
	const char *root = argv[1];
	int made = 0, kept = 0;
	int64_t bytes = 0;
	for (size_t s = 0; s < QC_LEN(demo); s++) {
		char *dir = path_join(root, demo[s].dir);
		if (mkdir_all(dir) != 0) {
			qerr e;
			qerr_sys(&e, errno, "mkdir", dir);
			fprintf(stderr, "mkdemo: %s\n", e.msg);
			return 1;
		}
		for (int i = 1; i <= demo[s].count; i++) {
			char name[64];
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
			snprintf(name, sizeof name, demo[s].name, i);
#pragma GCC diagnostic pop
			char *p = path_join(dir, name);
			bytes += demo[s].size;
			struct stat st;
			if (stat(p, &st) == 0 && st.st_size == demo[s].size) {
				kept++;
				free(p);
				continue;
			}
			qerr e;
			if (write_file(p, demo[s].size, (uint64_t)i, &e) != 0) {
				fprintf(stderr, "mkdemo: %s\n", e.msg);
				return 1;
			}
			free(p);
			made++;
		}
		free(dir);
	}
	printf("mkdemo: %d files written, %d already there, %.0f MB in all\n", made, kept, (double)bytes / 1e6);
	return 0;
}
