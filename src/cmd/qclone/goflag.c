/* goflag.c: the C stand-in for the part of Go's flag package qclone used: a
 * flag is -name or --name, its value -name=value or the next argument
 * (booleans take only -name=value), parsing stops at the first argument
 * that isn't a flag, and "--" there is consumed. The error texts are Go's,
 * since refusals print them. */
#include "cmd/qclone/qclone.h"

/* lower is Go's strconv lower: ASCII letters to lower case. */
static char lower(char c) { return (char)(c | ('x' - 'X')); }

/* underscore_ok is Go's strconv.underscoreOK: underscores only between
 * digits, or between a base prefix and a digit. */
static bool underscore_ok(const char *s)
{
	char saw = '^';
	size_t i = 0;
	if (s[0] == '-' || s[0] == '+')
		s++;
	bool hex = false;
	size_t n = strlen(s);
	if (n >= 2 && s[0] == '0' && (lower(s[1]) == 'b' || lower(s[1]) == 'o' || lower(s[1]) == 'x')) {
		i = 2;
		saw = '0';
		hex = lower(s[1]) == 'x';
	}
	for (; i < n; i++) {
		if ((s[i] >= '0' && s[i] <= '9') || (hex && lower(s[i]) >= 'a' && lower(s[i]) <= 'f')) {
			saw = '0';
			continue;
		}
		if (s[i] == '_') {
			if (saw != '0')
				return false;
			saw = '_';
			continue;
		}
		if (saw == '_')
			return false;
		saw = '!';
	}
	return saw != '_';
}

/* parse_int is Go's strconv.ParseInt(s, 0, 64): an optional sign, then
 * decimal, 0x hex, 0o or leading-0 octal, or 0b binary, with underscores
 * between digits. 0, or -1 on a syntax or range error. */
static int parse_int(const char *s0, int64_t *out)
{
	const char *s = s0;
	if (*s == 0)
		return -1;
	bool neg = false;
	if (*s == '+' || *s == '-') {
		neg = *s == '-';
		s++;
	}
	if (*s == 0)
		return -1;
	int base = 10;
	if (s[0] == '0') {
		if (strlen(s) >= 3 && lower(s[1]) == 'b') {
			base = 2;
			s += 2;
		} else if (strlen(s) >= 3 && lower(s[1]) == 'o') {
			base = 8;
			s += 2;
		} else if (strlen(s) >= 3 && lower(s[1]) == 'x') {
			base = 16;
			s += 2;
		} else {
			base = 8;
			s += 1;
		}
	}
	uint64_t n = 0;
	bool underscores = false, overflow = false;
	for (; *s; s++) {
		char c = *s;
		int d;
		if (c == '_') {
			underscores = true;
			continue;
		} else if (c >= '0' && c <= '9') {
			d = c - '0';
		} else if (lower(c) >= 'a' && lower(c) <= 'z') {
			d = lower(c) - 'a' + 10;
		} else {
			return -1;
		}
		if (d >= base)
			return -1;
		if (n > (UINT64_MAX - (uint64_t)d) / (uint64_t)base)
			overflow = true;
		else
			n = n * (uint64_t)base + (uint64_t)d;
	}
	if (underscores && !underscore_ok(s0))
		return -1;
	if (overflow)
		return -1;
	if (!neg && n > (uint64_t)INT64_MAX)
		return -1;
	if (neg && n > (uint64_t)INT64_MAX + 1)
		return -1;
	*out = neg ? (int64_t)(0 - n) : (int64_t)n;
	return 0;
}

/* parse_bool is Go's strconv.ParseBool. */
static int parse_bool(const char *s, bool *out)
{
	static const char *const yes[] = {"1", "t", "T", "TRUE", "true", "True"};
	static const char *const no[] = {"0", "f", "F", "FALSE", "false", "False"};
	for (size_t i = 0; i < QC_LEN(yes); i++)
		if (strcmp(s, yes[i]) == 0) {
			*out = true;
			return 0;
		}
	for (size_t i = 0; i < QC_LEN(no); i++)
		if (strcmp(s, no[i]) == 0) {
			*out = false;
			return 0;
		}
	return -1;
}

/* go_quote is Go's %q for the flag package's messages (strconv.Quote): the
 * printable ASCII as is, " and \ escaped, the rest as escapes. */
static void go_quote(sbuf *b, const char *s)
{
	sb_addc(b, '"');
	for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
		switch (*p) {
		case '"': sb_add(b, "\\\""); break;
		case '\\': sb_add(b, "\\\\"); break;
		case '\a': sb_add(b, "\\a"); break;
		case '\b': sb_add(b, "\\b"); break;
		case '\f': sb_add(b, "\\f"); break;
		case '\n': sb_add(b, "\\n"); break;
		case '\r': sb_add(b, "\\r"); break;
		case '\t': sb_add(b, "\\t"); break;
		case '\v': sb_add(b, "\\v"); break;
		default:
			if (*p < 0x20 || *p == 0x7f)
				sb_printf(b, "\\x%02x", *p);
			else
				sb_addc(b, (char)*p); /* UTF-8 passes through, as Go prints valid runes */
		}
	}
	sb_addc(b, '"');
}

static const goflag *find(const goflag *defs, size_t n, const char *name, size_t len, size_t *idx)
{
	for (size_t i = 0; i < n; i++)
		if (strlen(defs[i].name) == len && memcmp(defs[i].name, name, len) == 0) {
			*idx = i;
			return &defs[i];
		}
	return NULL;
}

long goflag_parse(const goflag *defs, size_t ndefs, bool *set, char *const *args, size_t n, char **msg)
{
	size_t i = 0;
	while (i < n) {
		const char *s = args[i];
		size_t len = strlen(s);
		if (len < 2 || s[0] != '-')
			return (long)i;
		size_t minuses = 1;
		if (s[1] == '-') {
			minuses++;
			if (len == 2) /* "--" terminates the flags */
				return (long)(i + 1);
		}
		const char *name = s + minuses;
		if (name[0] == 0 || name[0] == '-' || name[0] == '=') {
			*msg = xasprintf("bad flag syntax: %s", s);
			return -1;
		}
		i++;
		size_t nlen = strlen(name);
		bool has_value = false;
		const char *value = "";
		for (size_t k = 1; k < nlen; k++) { /* equals cannot be first */
			if (name[k] == '=') {
				value = name + k + 1;
				has_value = true;
				nlen = k;
				break;
			}
		}
		size_t idx = 0;
		const goflag *fl = find(defs, ndefs, name, nlen, &idx);
		if (fl == NULL) {
			*msg = xasprintf("flag provided but not defined: -%.*s", (int)nlen, name);
			return -1;
		}
		sbuf b = {0};
		if (fl->kind == GOFLAG_BOOL) { /* doesn't need an argument */
			bool v = true;
			if (has_value && parse_bool(value, &v) != 0) {
				sb_add(&b, "invalid boolean value ");
				go_quote(&b, value);
				sb_printf(&b, " for -%s: parse error", fl->name);
				*msg = sb_take(&b);
				return -1;
			}
			*(bool *)fl->p = v;
		} else {
			if (!has_value && i < n) { /* the value is the next argument */
				has_value = true;
				value = args[i++];
			}
			if (!has_value) {
				*msg = xasprintf("flag needs an argument: -%s", fl->name);
				return -1;
			}
			if (fl->kind == GOFLAG_INT) {
				int64_t v;
				if (parse_int(value, &v) != 0) {
					sb_add(&b, "invalid value ");
					go_quote(&b, value);
					sb_printf(&b, " for flag -%s: parse error", fl->name);
					*msg = sb_take(&b);
					return -1;
				}
				*(int64_t *)fl->p = v;
			} else {
				*(const char **)fl->p = value;
			}
		}
		set[idx] = true;
	}
	return (long)i;
}
