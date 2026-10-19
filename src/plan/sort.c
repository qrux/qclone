/* sort.c: the orders a walk takes a folder's entries in, the layouts that
 * pick them, Finder's order off macOS, and plan_existing. See plan.h. */
#include "plan/internal.h"

/* --- sorting a folder's entries ---------------------------------------------- */

static int by_bytes(const void *a, const void *b)
{
	return strcmp(((const plan_dent *)a)->name, ((const plan_dent *)b)->name);
}

/* finder_sorted puts ents in Finder's name order. */
static void finder_sorted(plan_dent *ents, size_t n)
{
	if (n < 2)
		return;
	const char **names = xmalloc(n * sizeof *names);
	size_t *order = xmalloc(n * sizeof *order);
	plan_dent *tmp = xmalloc(n * sizeof *tmp);
	for (size_t i = 0; i < n; i++)
		names[i] = ents[i].name;
	plan_finder_order(names, n, order);
	for (size_t i = 0; i < n; i++)
		tmp[i] = ents[order[i]];
	memcpy(ents, tmp, n * sizeof *tmp);
	free(tmp);
	free(order);
	free(names);
}

void plan_sort_entries(plan_sort s, plan_dent *ents, size_t n)
{
	switch (s) {
	case PLAN_SORT_DIRENT:
		break;
	case PLAN_SORT_BYTES:
		if (n > 1)
			qsort(ents, n, sizeof *ents, by_bytes);
		break;
	case PLAN_SORT_FINDER: {
		/* the folder's own files (everything not a folder), then its folders */
		if (n == 0)
			break;
		plan_dent *out = xmalloc(n * sizeof *out);
		size_t nf = 0;
		for (size_t i = 0; i < n; i++)
			if (!ents[i].is_dir)
				out[nf++] = ents[i];
		size_t nd = nf;
		for (size_t i = 0; i < n; i++)
			if (ents[i].is_dir)
				out[nd++] = ents[i];
		finder_sorted(out, nf);
		finder_sorted(out + nf, n - nf);
		memcpy(ents, out, n * sizeof *out);
		free(out);
		break;
	}
	}
}

/* --- layouts ------------------------------------------------------------------ */

int plan_parse_layout(const char *s, plan_layout *out, qerr *err)
{
	if (strcmp(s, "unix") == 0)
		*out = PLAN_LAYOUT_UNIX;
	else if (strcmp(s, "finder") == 0)
		*out = PLAN_LAYOUT_FINDER;
	else {
		qerr_set(err, 0, "--layout must be finder or unix, not \"%s\"", s);
		*out = PLAN_LAYOUT_UNIX;
		return -1;
	}
	return 0;
}

const char *plan_layout_string(plan_layout l)
{
	static const char *const names[] = {"unix", "finder"};
	if ((unsigned)l >= QC_LEN(names))
		qc_fatal("plan: layout %d out of range", (int)l);
	return names[l];
}

plan_sort plan_layout_sort(plan_layout l) { return l == PLAN_LAYOUT_FINDER ? PLAN_SORT_FINDER : PLAN_SORT_BYTES; }

plan_layout plan_default_layout(const char *fstype)
{
	if (strcmp(fstype, "apfs") == 0 || strcmp(fstype, "hfs") == 0)
		return PLAN_LAYOUT_FINDER;
	return PLAN_LAYOUT_UNIX;
}

/* --- Go's UTF-8 and case mapping -------------------------------------------------- */

int32_t plan_decode_rune(const char *str, size_t n, size_t *w)
{
	const unsigned char *s = (const unsigned char *)str;
	*w = 1;
	if (n == 0)
		return 0xfffd;
	unsigned c = s[0];
	if (c < 0x80)
		return (int32_t)c;
	size_t need;
	unsigned lo = 0x80, hi = 0xbf;
	if (c >= 0xc2 && c <= 0xdf)
		need = 2;
	else if (c >= 0xe0 && c <= 0xef) {
		need = 3;
		if (c == 0xe0)
			lo = 0xa0;
		else if (c == 0xed)
			hi = 0x9f; /* no surrogates */
	} else if (c >= 0xf0 && c <= 0xf4) {
		need = 4;
		if (c == 0xf0)
			lo = 0x90;
		else if (c == 0xf4)
			hi = 0x8f; /* nothing past U+10FFFF */
	} else
		return 0xfffd;
	if (n < need || s[1] < lo || s[1] > hi)
		return 0xfffd;
	for (size_t i = 2; i < need; i++)
		if (s[i] < 0x80 || s[i] > 0xbf)
			return 0xfffd;
	*w = need;
	if (need == 2)
		return (int32_t)(((c & 0x1f) << 6) | (s[1] & 0x3f));
	if (need == 3)
		return (int32_t)(((c & 0x0f) << 12) | ((s[1] & 0x3fu) << 6) | (s[2] & 0x3f));
	return (int32_t)(((c & 0x07) << 18) | ((s[1] & 0x3fu) << 12) | ((s[2] & 0x3fu) << 6) | (s[3] & 0x3f));
}

static void encode_rune(sbuf *b, int32_t r)
{
	char t[4];
	if (r < 0x80) {
		sb_addc(b, (char)r);
	} else if (r < 0x800) {
		t[0] = (char)(0xc0 | (r >> 6));
		t[1] = (char)(0x80 | (r & 0x3f));
		sb_addn(b, t, 2);
	} else if (r < 0x10000) {
		t[0] = (char)(0xe0 | (r >> 12));
		t[1] = (char)(0x80 | ((r >> 6) & 0x3f));
		t[2] = (char)(0x80 | (r & 0x3f));
		sb_addn(b, t, 3);
	} else {
		t[0] = (char)(0xf0 | (r >> 18));
		t[1] = (char)(0x80 | ((r >> 12) & 0x3f));
		t[2] = (char)(0x80 | ((r >> 6) & 0x3f));
		t[3] = (char)(0x80 | (r & 0x3f));
		sb_addn(b, t, 4);
	}
}

#define IN(a, b) (r >= (a) && r <= (b))
#define EVEN_UP (r | 1)                /* a pair run with capitals on even code points */
#define ODD_UP ((r & 1) ? r + 1 : r)   /* ... and on odd ones */

/* Unicode's simple lowercase mapping (what Go's unicode.ToLower gives) for
 * Latin (Basic, Latin-1, Extended-A, -B, -C, -D and Additional), Greek and
 * Greek Extended, Cyrillic and its extensions, Armenian, Georgian, Cherokee,
 * Glagolitic, Coptic, the letterlike symbols, Roman numerals, circled
 * letters, fullwidth Latin, Deseret, Osage, Old Hungarian, Warang Citi,
 * Medefaidrin and Adlam. Anything else is returned as is. */
int32_t plan_rune_lower(int32_t r)
{
	if (r < 0x80)
		return IN('A', 'Z') ? r + 32 : r;
	if (r < 0x100)
		return (IN(0xc0, 0xde) && r != 0xd7) ? r + 32 : r;
	if (r < 0x250) {
		if (r == 0x130)
			return 0x69;
		if (r == 0x178)
			return 0xff;
		if (IN(0x100, 0x12f) || IN(0x132, 0x137) || IN(0x14a, 0x177) || IN(0x1de, 0x1ef) || IN(0x1f8, 0x21f) ||
		    IN(0x222, 0x233) || IN(0x246, 0x24f) || IN(0x1a0, 0x1a5) || IN(0x182, 0x185))
			return EVEN_UP;
		if (IN(0x139, 0x148) || IN(0x179, 0x17e) || IN(0x1cd, 0x1dc))
			return ODD_UP;
		switch (r) {
		case 0x181: return 0x253;
		case 0x186: return 0x254;
		case 0x187: return 0x188;
		case 0x189: return 0x256;
		case 0x18a: return 0x257;
		case 0x18b: return 0x18c;
		case 0x18e: return 0x1dd;
		case 0x18f: return 0x259;
		case 0x190: return 0x25b;
		case 0x191: return 0x192;
		case 0x193: return 0x260;
		case 0x194: return 0x263;
		case 0x196: return 0x269;
		case 0x197: return 0x268;
		case 0x198: return 0x199;
		case 0x19c: return 0x26f;
		case 0x19d: return 0x272;
		case 0x19f: return 0x275;
		case 0x1a6: return 0x280;
		case 0x1a7: return 0x1a8;
		case 0x1a9: return 0x283;
		case 0x1ac: return 0x1ad;
		case 0x1ae: return 0x288;
		case 0x1af: return 0x1b0;
		case 0x1b1: return 0x28a;
		case 0x1b2: return 0x28b;
		case 0x1b3: return 0x1b4;
		case 0x1b5: return 0x1b6;
		case 0x1b7: return 0x292;
		case 0x1b8: return 0x1b9;
		case 0x1bc: return 0x1bd;
		case 0x1c4: case 0x1c5: return 0x1c6;
		case 0x1c7: case 0x1c8: return 0x1c9;
		case 0x1ca: case 0x1cb: return 0x1cc;
		case 0x1f1: case 0x1f2: return 0x1f3;
		case 0x1f4: return 0x1f5;
		case 0x1f6: return 0x195;
		case 0x1f7: return 0x1bf;
		case 0x220: return 0x19e;
		case 0x23a: return 0x2c65;
		case 0x23b: return 0x23c;
		case 0x23d: return 0x19a;
		case 0x23e: return 0x2c66;
		case 0x241: return 0x242;
		case 0x243: return 0x180;
		case 0x244: return 0x289;
		case 0x245: return 0x28c;
		}
		return r;
	}
	if (r < 0x400) { /* Greek and Coptic */
		if (IN(0x391, 0x3a1) || IN(0x3a3, 0x3ab))
			return r + 32;
		if (IN(0x388, 0x38a))
			return r + 37;
		if (IN(0x370, 0x373) || IN(0x3d8, 0x3ef))
			return EVEN_UP;
		if (IN(0x3fd, 0x3ff))
			return r - 130;
		switch (r) {
		case 0x376: return 0x377;
		case 0x37f: return 0x3f3;
		case 0x386: return 0x3ac;
		case 0x38c: return 0x3cc;
		case 0x38e: return 0x3cd;
		case 0x38f: return 0x3ce;
		case 0x3cf: return 0x3d7;
		case 0x3f4: return 0x3b8;
		case 0x3f7: return 0x3f8;
		case 0x3f9: return 0x3f2;
		case 0x3fa: return 0x3fb;
		}
		return r;
	}
	if (r < 0x530) { /* Cyrillic and its supplement */
		if (IN(0x400, 0x40f))
			return r + 80;
		if (IN(0x410, 0x42f))
			return r + 32;
		if (IN(0x460, 0x481) || IN(0x48a, 0x4bf) || IN(0x4d0, 0x52f))
			return EVEN_UP;
		if (r == 0x4c0)
			return 0x4cf;
		if (IN(0x4c1, 0x4ce))
			return ODD_UP;
		return r;
	}
	if (IN(0x531, 0x556))
		return r + 48; /* Armenian */
	if (IN(0x10a0, 0x10c5) || r == 0x10c7 || r == 0x10cd)
		return r + 7264; /* Georgian Asomtavruli */
	if (IN(0x13a0, 0x13ef))
		return r + 38864; /* Cherokee */
	if (IN(0x13f0, 0x13f5))
		return r + 8;
	if (IN(0x1c90, 0x1cba) || IN(0x1cbd, 0x1cbf))
		return r - 3008; /* Georgian Mtavruli */
	if (IN(0x1e00, 0x1e95) || IN(0x1ea0, 0x1eff))
		return EVEN_UP; /* Latin Extended Additional */
	if (r == 0x1e9e)
		return 0xdf;
	if (IN(0x1f00, 0x1fff)) { /* Greek Extended */
		if (IN(0x1f08, 0x1f0f) || IN(0x1f18, 0x1f1d) || IN(0x1f28, 0x1f2f) || IN(0x1f38, 0x1f3f) ||
		    IN(0x1f48, 0x1f4d) || r == 0x1f59 || r == 0x1f5b || r == 0x1f5d || r == 0x1f5f ||
		    IN(0x1f68, 0x1f6f) || IN(0x1f88, 0x1f8f) || IN(0x1f98, 0x1f9f) || IN(0x1fa8, 0x1faf) ||
		    IN(0x1fb8, 0x1fb9) || IN(0x1fd8, 0x1fd9) || IN(0x1fe8, 0x1fe9))
			return r - 8;
		if (IN(0x1fba, 0x1fbb))
			return r - 74;
		if (IN(0x1fc8, 0x1fcb))
			return r - 86;
		if (IN(0x1fda, 0x1fdb))
			return r - 100;
		if (IN(0x1fea, 0x1feb))
			return r - 112;
		if (IN(0x1ff8, 0x1ff9))
			return r - 128;
		if (IN(0x1ffa, 0x1ffb))
			return r - 126;
		switch (r) {
		case 0x1fbc: return 0x1fb3;
		case 0x1fcc: return 0x1fc3;
		case 0x1fec: return 0x1fe5;
		case 0x1ffc: return 0x1ff3;
		}
		return r;
	}
	switch (r) { /* letterlike symbols */
	case 0x2126: return 0x3c9;
	case 0x212a: return 0x6b;
	case 0x212b: return 0xe5;
	case 0x2132: return 0x214e;
	case 0x2183: return 0x2184;
	}
	if (IN(0x2160, 0x216f))
		return r + 16; /* Roman numerals */
	if (IN(0x24b6, 0x24cf))
		return r + 26; /* circled letters */
	if (IN(0x2c00, 0x2c2f))
		return r + 48; /* Glagolitic */
	if (IN(0x2c60, 0x2c7f)) { /* Latin Extended-C */
		if (IN(0x2c67, 0x2c6c))
			return ODD_UP;
		if (IN(0x2c7e, 0x2c7f))
			return r - 10815;
		switch (r) {
		case 0x2c60: return 0x2c61;
		case 0x2c62: return 0x26b;
		case 0x2c63: return 0x1d7d;
		case 0x2c64: return 0x27d;
		case 0x2c6d: return 0x251;
		case 0x2c6e: return 0x271;
		case 0x2c6f: return 0x250;
		case 0x2c70: return 0x252;
		case 0x2c72: return 0x2c73;
		case 0x2c75: return 0x2c76;
		}
		return r;
	}
	if (IN(0x2c80, 0x2ce3))
		return EVEN_UP; /* Coptic */
	if (r == 0x2ceb || r == 0x2ced)
		return r + 1;
	if (r == 0x2cf2)
		return 0x2cf3;
	if (IN(0xa640, 0xa66d) || IN(0xa680, 0xa69b))
		return EVEN_UP; /* Cyrillic Extended-B */
	if (IN(0xa722, 0xa72f) || IN(0xa732, 0xa76f) || IN(0xa77e, 0xa787) || IN(0xa790, 0xa793) ||
	    IN(0xa796, 0xa7a9))
		return EVEN_UP; /* Latin Extended-D */
	if (r == 0xa779 || r == 0xa77b || r == 0xa78b)
		return r + 1;
	if (r == 0xa77d)
		return 0x1d79;
	if (r == 0xa78d)
		return 0x265;
	if (r == 0xa7aa)
		return 0x266;
	if (IN(0xff21, 0xff3a))
		return r + 32; /* fullwidth Latin */
	if (IN(0x10400, 0x10427) || IN(0x104b0, 0x104d3))
		return r + 40; /* Deseret, Osage */
	if (IN(0x10c80, 0x10cb2))
		return r + 64; /* Old Hungarian */
	if (IN(0x118a0, 0x118bf) || IN(0x16e40, 0x16e5f))
		return r + 32; /* Warang Citi, Medefaidrin */
	if (IN(0x1e900, 0x1e921))
		return r + 34; /* Adlam */
	return r;
}

#undef IN
#undef EVEN_UP
#undef ODD_UP

char *plan_to_lower(const char *s)
{
	bool ascii = true;
	for (const char *c = s; *c; c++)
		if ((unsigned char)*c >= 0x80)
			ascii = false;
	if (ascii) {
		char *o = xstrdup(s);
		for (char *c = o; *c; c++)
			if (*c >= 'A' && *c <= 'Z')
				*c = (char)(*c + 32);
		return o;
	}
	sbuf b = {0};
	size_t n = strlen(s);
	for (size_t i = 0; i < n;) {
		size_t w;
		int32_t r = plan_decode_rune(s + i, n - i, &w);
		encode_rune(&b, plan_rune_lower(r)); /* an invalid byte becomes U+FFFD's encoding */
		i += w;
	}
	return sb_take(&b);
}

/* --- Finder's order, off macOS ----------------------------------------------------- */

static bool is_digit(char c) { return c >= '0' && c <= '9'; }

bool plan_less_finder(const char *a, const char *b)
{
	size_t la = strlen(a), lb = strlen(b), i = 0, j = 0;
	while (i < la && j < lb) {
		if (is_digit(a[i]) && is_digit(b[j])) {
			size_t si = i, sj = j;
			while (i < la && is_digit(a[i]))
				i++;
			while (j < lb && is_digit(b[j]))
				j++;
			while (si < i && a[si] == '0') /* the values, without leading zeros */
				si++;
			while (sj < j && b[sj] == '0')
				sj++;
			size_t na = i - si, nb = j - sj;
			if (na != nb)
				return na < nb;
			int c = memcmp(a + si, b + sj, na);
			if (c != 0)
				return c < 0;
			continue;
		}
		size_t wa, wb;
		int32_t ra = plan_rune_lower(plan_decode_rune(a + i, la - i, &wa));
		int32_t rb = plan_rune_lower(plan_decode_rune(b + j, lb - j, &wb));
		if (ra != rb)
			return ra < rb;
		i += wa;
		j += wb;
	}
	if (la - i != lb - j)
		return la - i < lb - j;
	return strcmp(a, b) < 0;
}

/* --- plan_existing ------------------------------------------------------------------- */

char *plan_existing(const char *path)
{
	char *cur = xstrdup(path);
	for (;;) {
		struct stat st;
		int r;
		while ((r = stat(cur, &st)) != 0 && errno == EINTR) {
		}
		if (r == 0)
			return cur;
		char *parent = path_dir(cur);
		if (strcmp(parent, cur) == 0) {
			free(parent);
			return cur;
		}
		free(cur);
		cur = parent;
	}
}
