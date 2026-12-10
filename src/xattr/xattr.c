/* xattr.c: see xattr.h. */
#include "xattr/xattr.h"
#include "xattr/internal.h"

bool xattr_not_supported(const qerr *e) { return e != NULL && e->code == ENOTSUP; }

int xattr_errno(qerr *err, int code)
{
	if (code == ENOTSUP)
		return qerr_set(err, code, "%s", XATTR_NOT_SUPPORTED_MSG);
	return ({ char et_[128]; qerr_set(err, code, "%s", errno_text(code, et_)); });
}

uint8_t *xattr_get(const char *path, const char *name, size_t *n, qerr *err)
{
	qerr e;
	for (size_t size = 256;;) {
		uint8_t *buf = xmalloc(size);
		ssize_t r = xattr_sys_get(path, name, buf, size, &e);
		if (r < 0 && e.code == ERANGE) {
			free(buf);
			if ((r = xattr_sys_get(path, name, NULL, 0, &e)) < 0) {
				if (err)
					*err = e;
				return NULL;
			}
			size = (size_t)r + 64; /* it may grow between the calls */
			continue;
		}
		if (r < 0) {
			free(buf);
			if (err)
				*err = e;
			return NULL;
		}
		*n = (size_t)r;
		return buf;
	}
}

static int cmp_str(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

int xattr_list(const char *path, strvec *out, qerr *err)
{
	strvec_free(out);
	qerr e;
	for (size_t size = 1024;;) {
		char *buf = xmalloc(size);
		ssize_t r = xattr_sys_list(path, buf, size, &e);
		if (r < 0 && e.code == ERANGE) {
			free(buf);
			if ((r = xattr_sys_list(path, NULL, 0, &e)) < 0) {
				if (err)
					*err = e;
				return -1;
			}
			size = (size_t)r + 256;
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

int xattr_set(const char *path, const char *name, const void *value, size_t n, qerr *err)
{
	return xattr_sys_set(path, name, value, n, err);
}

int xattr_fset(int fd, const char *name, const void *value, size_t n, qerr *err)
{
	return xattr_sys_fset(fd, name, value, n, err);
}

int xattr_remove(const char *path, const char *name, qerr *err)
{
	qerr e;
	if (xattr_sys_remove(path, name, &e) != 0 && !xattr_is_missing(&e)) {
		if (err)
			*err = e;
		return -1;
	}
	return 0;
}

int xattr_copy(const char *src, const char *dst, bool (*keep)(const char *name, void *ctx), void *ctx,
               qerr *err)
{
	strvec names = {0};
	qerr e;
	if (xattr_list(src, &names, &e) != 0) {
		if (xattr_not_supported(&e))
			return 0;
		if (err)
			*err = e;
		return -1;
	}
	bool failed = false;
	for (size_t i = 0; i < names.n; i++) {
		const char *name = names.v[i];
		if (keep != NULL && !keep(name, ctx))
			continue;
		size_t n;
		uint8_t *v = xattr_get(src, name, &n, &e);
		int r = v == NULL ? -1 : xattr_set(dst, name, v, n, &e);
		free(v);
		if (r != 0 && !xattr_is_missing(&e) && !failed) {
			failed = true;
			if (err)
				*err = e;
		}
	}
	strvec_free(&names);
	return failed ? -1 : 0;
}
