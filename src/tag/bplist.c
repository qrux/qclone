/* bplist.c: Finder keeps an item's tags in one attribute, a binary property
 * list holding an array of strings ("Yellow\n5": the name, a newline, the
 * color's number). This file reads and writes just that shape; anything else
 * is an error, and the caller then leaves the item's tags alone. */
#include "tag/tag.h"

static int shape(qerr *err)
{
	return qerr_set(err, 0, "tags: not a binary property list holding an array of strings");
}

/* be reads a big-endian unsigned number of w bytes. */
static uint64_t be(const uint8_t *p, size_t w)
{
	uint64_t v = 0;
	for (size_t i = 0; i < w; i++)
		v = v << 8 | p[i];
	return v;
}

/* utf8_put appends rune r, encoded, to s. */
static void utf8_put(sbuf *s, uint32_t r)
{
	char c[4];
	size_t n;
	if (r < 0x80) {
		c[0] = (char)r;
		n = 1;
	} else if (r < 0x800) {
		c[0] = (char)(0xC0 | r >> 6);
		c[1] = (char)(0x80 | (r & 0x3F));
		n = 2;
	} else if (r < 0x10000) {
		c[0] = (char)(0xE0 | r >> 12);
		c[1] = (char)(0x80 | (r >> 6 & 0x3F));
		c[2] = (char)(0x80 | (r & 0x3F));
		n = 3;
	} else {
		c[0] = (char)(0xF0 | r >> 18);
		c[1] = (char)(0x80 | (r >> 12 & 0x3F));
		c[2] = (char)(0x80 | (r >> 6 & 0x3F));
		c[3] = (char)(0x80 | (r & 0x3F));
		n = 4;
	}
	sb_addn(s, c, n);
}

/* utf8_next decodes one rune from s (n bytes left) as Go's
 * utf8.DecodeRuneInString does: a byte that doesn't start a valid encoding
 * is U+FFFD, one byte wide. */
static uint32_t utf8_next(const uint8_t *s, size_t n, size_t *width)
{
	uint8_t b0 = s[0];
	*width = 1;
	if (b0 < 0x80)
		return b0;
	size_t need;
	uint8_t lo = 0x80, hi = 0xBF;
	if (b0 >= 0xC2 && b0 <= 0xDF) {
		need = 2;
	} else if (b0 >= 0xE0 && b0 <= 0xEF) {
		need = 3;
		if (b0 == 0xE0)
			lo = 0xA0;
		else if (b0 == 0xED)
			hi = 0x9F;
	} else if (b0 >= 0xF0 && b0 <= 0xF4) {
		need = 4;
		if (b0 == 0xF0)
			lo = 0x90;
		else if (b0 == 0xF4)
			hi = 0x8F;
	} else {
		return 0xFFFD;
	}
	if (n < need || s[1] < lo || s[1] > hi)
		return 0xFFFD;
	for (size_t i = 2; i < need; i++)
		if (s[i] < 0x80 || s[i] > 0xBF)
			return 0xFFFD;
	*width = need;
	if (need == 2)
		return (uint32_t)(b0 & 0x1F) << 6 | (s[1] & 0x3F);
	if (need == 3)
		return (uint32_t)(b0 & 0x0F) << 12 | (uint32_t)(s[1] & 0x3F) << 6 | (s[2] & 0x3F);
	return (uint32_t)(b0 & 0x07) << 18 | (uint32_t)(s[1] & 0x3F) << 12 | (uint32_t)(s[2] & 0x3F) << 6 |
	       (s[3] & 0x3F);
}

/* length reads the count of the object at o: in its low nibble, or an int
 * that follows. */
static bool length(const uint8_t *b, size_t len, uint64_t o, uint64_t *n, uint64_t *start)
{
	*n = b[o] & 0x0f;
	*start = o + 1;
	if (*n != 0x0f)
		return true;
	if (*start >= len || b[*start] >> 4 != 0x1)
		return false;
	uint64_t w = (uint64_t)1 << (b[*start] & 0x0f);
	if (*start + 1 + w > len || w > 8)
		return false;
	*n = be(b + *start + 1, (size_t)w);
	*start += 1 + w;
	return true;
}

int tag_decode(const uint8_t *b, size_t len, strvec *out, qerr *err)
{
	strvec_free(out);
	if (len < 8 + 32 || memcmp(b, "bplist00", 8) != 0)
		return shape(err);
	const uint8_t *t = b + len - 32;
	uint64_t off_size = t[6], ref_size = t[7];
	uint64_t nobj = be(t + 8, 8), top = be(t + 16, 8), table = be(t + 24, 8);
	if (off_size < 1 || off_size > 8 || ref_size < 1 || ref_size > 8 || nobj == 0 || nobj > 1 << 16 ||
	    top >= nobj || table >= len || table + nobj * off_size > len - 32)
		return shape(err);
	/* the offset of object i, which must lie between the header and the table */
#define OFFSET(i, o) ((o) = be(b + table + (i) * off_size, off_size), (o) >= 8 && (o) < table)
	uint64_t o, n, start;
	if (!OFFSET(top, o) || b[o] >> 4 != 0xA)
		return shape(err);
	/* Counts past the table can't fit; Go crashed on some of them, which
	 * are refused here. */
	if (!length(b, len, o, &n, &start) || n > table || start + n * ref_size > table)
		return shape(err);
	for (uint64_t i = 0; i < n; i++) {
		uint64_t ref = be(b + start + i * ref_size, ref_size), so, k, s;
		if (ref >= nobj || !OFFSET(ref, so) || !length(b, len, so, &k, &s) || k > table)
			goto bad;
		switch (b[so] >> 4) {
		case 0x5: /* ASCII */
			if (s + k > table || memchr(b + s, 0, k) != NULL)
				goto bad;
			vec_push(out, xstrndup((const char *)b + s, k));
			break;
		case 0x6: { /* UTF-16, big-endian */
			if (s + 2 * k > table)
				goto bad;
			sbuf u = {0};
			for (uint64_t j = 0; j < k; j++) {
				uint32_t r = (uint32_t)be(b + s + 2 * j, 2);
				if (r >= 0xD800 && r < 0xDC00 && j + 1 < k) {
					uint32_t r2 = (uint32_t)be(b + s + 2 * (j + 1), 2);
					if (r2 >= 0xDC00 && r2 < 0xE000) {
						r = 0x10000 + ((r - 0xD800) << 10 | (r2 - 0xDC00));
						j++;
					} else {
						r = 0xFFFD;
					}
				} else if (r >= 0xD800 && r < 0xE000) {
					r = 0xFFFD;
				}
				if (r == 0) {
					sb_free(&u);
					goto bad;
				}
				utf8_put(&u, r);
			}
			vec_push(out, sb_take(&u));
			break;
		}
		default:
			goto bad;
		}
	}
#undef OFFSET
	return 0;
bad:
	strvec_free(out);
	return shape(err);
}

typedef VEC(uint8_t) bytes;

/* put_len appends an object's marker with its count n: in the low nibble, or
 * an int that follows. */
static void put_len(bytes *b, uint8_t marker, size_t n)
{
	if (n < 15) {
		vec_push(b, (uint8_t)(marker | n));
		return;
	}
	vec_push(b, marker | 0x0f);
	if (n < 1 << 8) {
		vec_push(b, 0x10);
		vec_push(b, (uint8_t)n);
	} else if (n < 1 << 16) {
		vec_push(b, 0x11);
		vec_push(b, (uint8_t)(n >> 8));
		vec_push(b, (uint8_t)n);
	} else {
		vec_push(b, 0x12);
		vec_push(b, (uint8_t)(n >> 24));
		vec_push(b, (uint8_t)(n >> 16));
		vec_push(b, (uint8_t)(n >> 8));
		vec_push(b, (uint8_t)n);
	}
}

uint8_t *tag_encode(char *const *tags, size_t count, size_t *n)
{
	bytes b = {0};
	for (const char *m = "bplist00"; *m; m++)
		vec_push(&b, (uint8_t)*m);
	int ref_size = count + 1 > 255 ? 2 : 1;
	VEC(size_t) offsets = {0};
	vec_push(&offsets, b.n);
	put_len(&b, 0xA0, count);
	for (size_t i = 0; i < count; i++) {
		size_t r = i + 1;
		if (ref_size == 2)
			vec_push(&b, (uint8_t)(r >> 8));
		vec_push(&b, (uint8_t)r);
	}
	for (size_t i = 0; i < count; i++) {
		const uint8_t *s = (const uint8_t *)tags[i];
		size_t len = strlen(tags[i]);
		vec_push(&offsets, b.n);
		bool ascii = true;
		for (size_t j = 0; j < len; j++) {
			if (s[j] >= 0x80) {
				ascii = false;
				break;
			}
		}
		if (ascii) {
			put_len(&b, 0x50, len);
			vec_reserve(&b, b.n + len);
			memcpy(b.v + b.n, s, len);
			b.n += len;
			continue;
		}
		/* Go's utf16.Encode([]rune(s)): each rune, or U+FFFD for each byte
		 * that isn't valid UTF-8; above U+FFFF, a surrogate pair. */
		VEC(uint16_t) u = {0};
		for (size_t j = 0; j < len;) {
			size_t w;
			uint32_t r = utf8_next(s + j, len - j, &w);
			j += w;
			if (r < 0x10000) {
				vec_push(&u, (uint16_t)r);
			} else {
				r -= 0x10000;
				vec_push(&u, (uint16_t)(0xD800 + (r >> 10)));
				vec_push(&u, (uint16_t)(0xDC00 + (r & 0x3FF)));
			}
		}
		put_len(&b, 0x60, u.n);
		for (size_t j = 0; j < u.n; j++) {
			vec_push(&b, (uint8_t)(u.v[j] >> 8));
			vec_push(&b, (uint8_t)u.v[j]);
		}
		vec_free(&u);
	}
	size_t table = b.n;
	int off_size = 1;
	while (off_size < 8 && table >= (size_t)1 << (8 * off_size))
		off_size++;
	for (size_t i = 0; i < offsets.n; i++)
		for (int k = off_size - 1; k >= 0; k--)
			vec_push(&b, (uint8_t)(offsets.v[i] >> (8 * k)));
	uint8_t t[32] = {0};
	t[6] = (uint8_t)off_size;
	t[7] = (uint8_t)ref_size;
	for (int k = 0; k < 8; k++) {
		t[8 + k] = (uint8_t)((uint64_t)offsets.n >> (56 - 8 * k));
		t[24 + k] = (uint8_t)((uint64_t)table >> (56 - 8 * k));
	}
	vec_reserve(&b, b.n + 32);
	memcpy(b.v + b.n, t, 32);
	b.n += 32;
	vec_free(&offsets);
	*n = b.n;
	return b.v;
}
