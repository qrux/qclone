/* xattrnames.c: see xattrnames.h. */
#include "xattrnames/xattrnames.h"
#include "xattrnames/internal.h"

bool xattrnames_not_supported(const qerr *e) { return e != NULL && e->code == ENOTSUP; }

int xattrnames_errno(qerr *err, int code)
{
	if (code == ENOTSUP)
		return qerr_set(err, code, "%s", XATTRNAMES_NOT_SUPPORTED_MSG);
	return ({ char et_[128]; qerr_set(err, code, "%s", errno_text(code, et_)); });
}

static int cmp_str(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

int xattrnames_list(const char *path, strvec *out, qerr *err)
{
	strvec_free(out);
	qerr e;
	for (size_t size = 1024;;) {
		char *buf = xmalloc(size);
		ssize_t r = xattrnames_sys_list(path, buf, size, &e);
		if (r < 0 && e.code == ERANGE) {
			free(buf);
			if ((r = xattrnames_sys_list(path, NULL, 0, &e)) < 0) {
				if (err)
					*err = e;
				return -1;
			}
			size = (size_t)r + 256; /* it may grow between the calls */
			continue;
		}
		if (r < 0) {
			free(buf);
			if (err)
				*err = e;
			return -1;
		}
		size_t start = 0;
		for (size_t i = 0; i < (size_t)r; i++) {
			if (buf[i] == 0) {
				if (i > start)
					vec_push(out, xstrndup(buf + start, i - start));
				start = i + 1;
			}
		}
		free(buf);
		if (out->n > 1)
			qsort(out->v, out->n, sizeof *out->v, cmp_str);
		return 0;
	}
}
