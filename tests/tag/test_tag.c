/* test_tag.c: tag_test.go. */
#include "t.h"

#include "tag/tag.h"
#include "xattr/xattr.h"

/* joined shows tags as one string, each quoted, for messages and compares. */
static char *joined(char *const *tags, size_t n)
{
	sbuf b = {0};
	sb_addc(&b, '[');
	for (size_t i = 0; i < n; i++) {
		if (i)
			sb_addc(&b, ' ');
		sb_addc(&b, '"');
		for (const char *c = tags[i]; *c; c++) {
			if (*c == '\n')
				sb_add(&b, "\\n");
			else
				sb_addc(&b, *c);
		}
		sb_addc(&b, '"');
	}
	sb_addc(&b, ']');
	return sb_take(&b);
}

/* check_tags fails unless path's tags are want. */
#define CHECK_TAGS(path, what, ...)                                                                    \
	do {                                                                                               \
		char *want_[] = {__VA_ARGS__};                                                                 \
		strvec got_ = {0};                                                                             \
		tag_read((path), &got_, NULL);                                                                 \
		char *g_ = joined(got_.v, got_.n), *w_ = joined(want_, QC_LEN(want_));                         \
		REQUIRE(strcmp(g_, w_) == 0, "%s: %s, want %s", (what), g_, w_);                               \
		free(g_);                                                                                      \
		free(w_);                                                                                      \
		strvec_free(&got_);                                                                            \
	} while (0)

static void set_tags(const char *path, char *const *tags, size_t n)
{
	size_t len;
	uint8_t *b = tag_encode(tags, n, &len);
	xattr_set(path, TAG_ATTR, b, len, NULL);
	free(b);
}

static void round_trip(char *const *tags, size_t n)
{
	size_t len;
	uint8_t *b = tag_encode(tags, n, &len);
	strvec got = {0};
	qerr err;
	REQUIRE(tag_decode(b, len, &got, &err) == 0, "%s", err.msg);
	char *g = joined(got.v, got.n), *w = joined(tags, n);
	CHECK(strcmp(g, w) == 0, "%s came back %s", w, g);
	free(g);
	free(w);
	strvec_free(&got);
	free(b);
}

TEST(round_trip)
{
	round_trip(NULL, 0);
	char *one[] = {"Yellow\n5"};
	round_trip(one, QC_LEN(one));
	char *mixed[] = {"Work", "Red\n6", "Ünïcødé tag", "longlonglonglonglonglonglonglonglonglong"};
	round_trip(mixed, QC_LEN(mixed));
	char *many[300]; /* more than 255 objects: two-byte references */
	for (size_t i = 0; i < QC_LEN(many); i++)
		many[i] = "t";
	round_trip(many, QC_LEN(many));
	const char *garbage = "bplist00 garbage that is long enough to have a trailer......";
	strvec got = {0};
	CHECK(tag_decode((const uint8_t *)garbage, strlen(garbage), &got, NULL) != 0, "garbage decoded");
	strvec_free(&got);
}

/* What macOS itself writes (plutil makes the binary plist) reads back. */
TEST(reads_what_macos_writes)
{
#if !defined(__APPLE__)
	SKIP("macOS only");
#endif
	const char *dir = t_tmpdir();
	char *xml = path_join(dir, "t.plist");
	const char *text = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
	                   "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
	                   "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
	                   "<plist version=\"1.0\"><array><string>Green\n"
	                   "2</string><string>Projekt Ö</string></array></plist>";
	t_write_file(xml, text, strlen(text));
	char *out = NULL, *errs = NULL;
	char *conv[] = {"plutil", "-convert", "binary1", xml, NULL};
	if (t_run(conv, NULL, &out, &errs) != 0)
		SKIP("plutil: %s%s", out, errs);
	free(out);
	free(errs);
	size_t n;
	char *b = t_read_file(xml, &n);
	REQUIRE(b != NULL);
	strvec got = {0};
	qerr err;
	int r = tag_decode((const uint8_t *)b, n, &got, &err);
	char *want[] = {"Green\n2", "Projekt Ö"};
	char *g = joined(got.v, got.n), *w = joined(want, QC_LEN(want));
	REQUIRE(r == 0 && strcmp(g, w) == 0, "got %s, %s", g, r ? err.msg : "");
	free(g);
	free(w);
	free(b);
	strvec_free(&got);
	/* And plutil reads what this writes. */
	char *ours = path_join(dir, "ours.plist");
	char *mine[] = {"Yellow\n5", "Projekt Ö"};
	uint8_t *enc = tag_encode(mine, QC_LEN(mine), &n);
	t_write_file(ours, enc, n);
	free(enc);
	char *back[] = {"plutil", "-convert", "xml1", "-o", "-", ours, NULL};
	r = t_run(back, NULL, &out, &errs);
	REQUIRE(r == 0 && strstr(out, "Projekt Ö") != NULL && strstr(out, "Yellow") != NULL,
	        "plutil can't read ours: exit %d %s%s", r, out, errs);
	free(out);
	free(errs);
	free(xml);
	free(ours);
}

TEST(add_remove_leaves_others)
{
	if (!tag_enabled)
		SKIP("no Finder tags here");
	char *p = path_join(t_tmpdir(), "f");
	t_write_file(p, "", 0);
	qerr err;
	REQUIRE(tag_add(p, &err) == 0, "%s", err.msg);
	CHECK_TAGS(p, "after add", "Yellow\n5");
	REQUIRE(tag_remove(p, false, &err) == 0, "%s", err.msg);
	size_t n;
	uint8_t *v = xattr_get(p, TAG_ATTR, &n, &err);
	REQUIRE(v == NULL && xattr_is_missing(&err), "attribute left: %s", v ? "set" : err.msg);
	char *others[] = {"Work", "Red\n6"};
	set_tags(p, others, QC_LEN(others));
	tag_add(p, NULL);
	CHECK_TAGS(p, "with others", "Work", "Red\n6", "Yellow\n5");
	tag_remove(p, false, NULL);
	CHECK_TAGS(p, "others not kept", "Work", "Red\n6");
	/* An item whose source was yellow keeps it. */
	char *own[] = {"Yellow\n5"};
	set_tags(p, own, QC_LEN(own));
	tag_add(p, NULL);
	tag_remove(p, true, NULL);
	CHECK_TAGS(p, "own yellow lost", "Yellow\n5");
	/* Unreadable tags are left alone. */
	xattr_set(p, TAG_ATTR, "not a plist", 11, NULL);
	tag_add(p, NULL);
	v = xattr_get(p, TAG_ATTR, &n, NULL);
	REQUIRE(v != NULL && n == 11 && memcmp(v, "not a plist", 11) == 0, "damaged tags overwritten");
	free(v);
	free(p);
}
