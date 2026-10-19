/* scratch.c: the scratch store (spec v6.2 5.4.3): a spare SSD that holds what
 * the reorder buffer can't fit in RAM. Chunks are appended to segment files
 * of 256 MiB in a hidden folder of qclone's own on it; a segment is removed
 * once everything in it has been taken back, and the folder when the run
 * ends. It costs a second write and a second read of every byte that goes
 * through it, so it pays only when the seeks it saves on the source cost
 * more. */
#include "copier/internal.h"
#include "nocache/nocache.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/vfs.h>
#else
#include <sys/mount.h>
#include <sys/param.h>
#endif

/* cp_scratch_new makes qclone's folder under path, and takes as its capacity
 * what's free on that volume less 1 GiB. */
cp_scratch *cp_scratch_new(const char *path, qerr *err)
{
	struct statfs st;
	if (statfs(path, &st) != 0) {
		char t[128];
		qerr_set(err, errno, "%s", cp_errno_text(errno, t));
		return NULL;
	}
	int64_t free_bytes = (int64_t)st.f_bavail * (int64_t)st.f_bsize;
	char name[64];
	snprintf(name, sizeof name, ".qclone-scratch-%d", (int)getpid());
	char *dir = path_join(path, name);
	if (mkdir(dir, 0700) != 0) {
		qerr_sys(err, errno, "mkdir", dir);
		free(dir);
		return NULL;
	}
	cp_scratch *s = xcalloc(1, sizeof *s);
	s->dir = dir;
	s->cap = QC_MAX(free_bytes - (1LL << 30), (int64_t)0);
	pthread_mutex_init(&s->mu, NULL);
	return s;
}

void cp_scratch_free(cp_scratch *s)
{
	if (s == NULL)
		return;
	cp_scratch_close(s);
	vec_free(&s->segs);
	free(s->dir);
	pthread_mutex_destroy(&s->mu);
	free(s);
}

/* remove_seg closes and removes a segment; the caller holds s->mu. */
static void remove_seg(cp_scratch *s, cp_segment *seg)
{
	close(seg->fd);
	unlink(seg->name); /* qclone's own segment */
	for (size_t i = 0; i < s->segs.n; i++) {
		if (s->segs.v[i] == seg) {
			s->segs.v[i] = s->segs.v[--s->segs.n];
			break;
		}
	}
	free(seg->name);
	free(seg);
}

/* cp_scratch_put appends b and says where it went. */
int cp_scratch_put(cp_scratch *s, const void *b, int64_t n, cp_segment **out, int64_t *at, qerr *err)
{
	pthread_mutex_lock(&s->mu);
	int rc = 0;
	if (s->live + n > s->cap) {
		rc = qerr_set(err, 0, "the scratch disk is full");
		goto done;
	}
	if (s->cur == NULL || s->cur->size + n > CP_SEGMENT_SIZE) {
		s->n++;
		char num[16];
		snprintf(num, sizeof num, "%06d", s->n);
		char *name = path_join(s->dir, num);
		int fd = open(name, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
		if (fd < 0) {
			rc = qerr_sys(err, errno, "open", name);
			free(name);
			goto done;
		}
		nocache_set(fd); /* it's there to spare RAM: don't let the cache take it back */
		if (s->cur != NULL && s->cur->live == 0)
			remove_seg(s, s->cur);
		cp_segment *seg = xcalloc(1, sizeof *seg);
		seg->fd = fd;
		seg->name = name;
		s->cur = seg;
		vec_push(&s->segs, seg);
	}
	cp_segment *seg = s->cur;
	int64_t where = seg->size;
	for (int64_t done = 0; done < n;) {
		ssize_t k = pwrite(seg->fd, (const char *)b + done, (size_t)(n - done), where + done);
		if (k < 0 && errno == EINTR)
			continue;
		if (k < 0) {
			rc = qerr_sys(err, errno, "write", seg->name);
			goto done;
		}
		done += k;
	}
	seg->size += n;
	seg->live += n;
	s->live += n;
	*out = seg;
	*at = where;
done:
	pthread_mutex_unlock(&s->mu);
	return rc;
}

/* cp_scratch_take reads back n bytes at at in seg, and frees them; the
 * bytes are the caller's. */
uint8_t *cp_scratch_take(cp_scratch *s, cp_segment *seg, int64_t at, int64_t n, qerr *err)
{
	uint8_t *b = xmalloc((size_t)(n ? n : 1));
	ssize_t k = pread_full(seg->fd, b, (size_t)n, at);
	if (k < 0) {
		qerr_sys(err, errno, "read", seg->name);
		free(b);
		return NULL;
	}
	if (k < n) {
		qerr_set(err, 0, "EOF");
		free(b);
		return NULL;
	}
	cp_scratch_drop(s, seg, n);
	return b;
}

/* cp_scratch_drop frees n bytes of seg without reading them. */
void cp_scratch_drop(cp_scratch *s, cp_segment *seg, int64_t n)
{
	pthread_mutex_lock(&s->mu);
	seg->live -= n;
	s->live -= n;
	if (seg->live == 0 && seg != s->cur)
		remove_seg(s, seg);
	pthread_mutex_unlock(&s->mu);
}

int64_t cp_scratch_used(cp_scratch *s)
{
	pthread_mutex_lock(&s->mu);
	int64_t n = s->live;
	pthread_mutex_unlock(&s->mu);
	return n;
}

/* cp_scratch_close removes the segments it made, then its (now empty)
 * folder. */
void cp_scratch_close(cp_scratch *s)
{
	pthread_mutex_lock(&s->mu);
	while (s->segs.n > 0)
		remove_seg(s, s->segs.v[s->segs.n - 1]);
	s->cur = NULL;
	rmdir(s->dir);
	pthread_mutex_unlock(&s->mu);
}
