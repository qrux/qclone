/* tag.c: see tag.h. */
#include "tag/tag.h"

#include "xattr/xattr.h"

/* Finder's own yellow tag: its name, a newline, its color (5). */
static const char yellow[] = "Yellow\n5";

#if defined(__APPLE__)
bool tag_enabled = true;
#else
bool tag_enabled = false;
#endif

static bool is_yellow(const char *t) { return strcmp(t, "Yellow") == 0 || str_has_prefix(t, "Yellow\n"); }

bool tag_has_yellow(char *const *tags, size_t n)
{
	for (size_t i = 0; i < n; i++)
		if (is_yellow(tags[i]))
			return true;
	return false;
}

int tag_read(const char *path, strvec *out, qerr *err)
{
	strvec_free(out);
	size_t n;
	qerr e;
	uint8_t *b = xattr_get(path, TAG_ATTR, &n, &e);
	if (b == NULL) {
		if (xattr_is_missing(&e))
			return 0;
		if (err)
			*err = e;
		return -1;
	}
	int r = tag_decode(b, n, out, err);
	free(b);
	return r;
}

/* set writes tags to path's attribute. */
static int set(const char *path, const strvec *tags, qerr *err)
{
	size_t n;
	uint8_t *b = tag_encode(tags->v, tags->n, &n);
	int r = xattr_set(path, TAG_ATTR, b, n, err);
	free(b);
	return r;
}

int tag_add(const char *path, qerr *err)
{
	if (!tag_enabled)
		return 0;
	strvec tags = {0};
	if (tag_read(path, &tags, err) != 0)
		return -1;
	int r = 0;
	if (!tag_has_yellow(tags.v, tags.n)) {
		strvec_push(&tags, yellow);
		r = set(path, &tags, err);
	}
	strvec_free(&tags);
	return r;
}

int tag_remove(const char *path, bool keep, qerr *err)
{
	if (!tag_enabled || keep)
		return 0;
	strvec tags = {0};
	if (tag_read(path, &tags, err) != 0)
		return -1;
	int r = 0;
	if (tag_has_yellow(tags.v, tags.n)) {
		strvec rest = {0};
		for (size_t i = 0; i < tags.n; i++)
			if (!is_yellow(tags.v[i]))
				strvec_push(&rest, tags.v[i]);
		if (rest.n == 0)
			r = xattr_remove(path, TAG_ATTR, err);
		else
			r = set(path, &rest, err);
		strvec_free(&rest);
	}
	strvec_free(&tags);
	return r;
}
