/* test_source.c: Go's source_test.go (spec qclone-v7.3 7.18, 10.17, shaped
 * like 10.4's), whose go/ast checks become scans of the C sources, with
 * comments and string and character literals blanked first: the module's
 * only writing calls are xattr_remove and the error file's one open in
 * create_error_file. Everything else that could write, start a helper, read
 * file data or an attribute's value, or print on stdout or stderr fails the
 * test. */
#include "fixture.h"

#include <ctype.h>
#include <dirent.h>

/* blank keeps the shape of s (lines and offsets) with comments and the
 * insides of string and character literals turned into spaces. */
static char *blank(const char *s)
{
	char *out = xstrdup(s);
	size_t n = strlen(s);
	for (size_t i = 0; i < n;) {
		if (s[i] == '/' && s[i + 1] == '*') {
			size_t j = i + 2;
			while (j + 1 < n && !(s[j] == '*' && s[j + 1] == '/'))
				j++;
			for (size_t k = i; k < j + 2 && k < n; k++)
				if (out[k] != '\n')
					out[k] = ' ';
			i = j + 2;
		} else if (s[i] == '/' && s[i + 1] == '/') {
			while (i < n && s[i] != '\n')
				out[i++] = ' ';
		} else if (s[i] == '"' || s[i] == '\'') {
			char q = s[i];
			size_t j = i + 1;
			while (j < n && s[j] != q && s[j] != '\n') {
				if (s[j] == '\\')
					j++;
				j++;
			}
			for (size_t k = i + 1; k < j && k < n; k++)
				out[k] = ' ';
			i = j + 1;
		} else {
			i++;
		}
	}
	return out;
}

static bool ident_char(char c) { return isalnum((unsigned char)c) || c == '_'; }

static int line_of(const char *code, const char *p)
{
	int l = 1;
	for (const char *c = code; c < p; c++)
		l += *c == '\n';
	return l;
}

/* func_at is the name of the function whose body holds p: the last
 * identifier before "(" on the most recent line that starts in column 0
 * with a letter (the style every file here uses for function
 * definitions). */
static char *func_at(const char *code, const char *p)
{
	const char *best = NULL;
	for (const char *l = code; l < p; l++)
		if ((l == code || l[-1] == '\n') && (isalpha((unsigned char)*l) || *l == '_')) {
			const char *nl = strchr(l, '\n'), *paren = strchr(l, '(');
			if (paren != NULL && (nl == NULL || paren < nl))
				best = l;
		}
	if (best == NULL)
		return xstrdup("");
	const char *e = strchr(best, '(');
	while (e > best && !ident_char(e[-1]))
		e--;
	const char *b = e;
	while (b > best && ident_char(b[-1]))
		b--;
	return xstrndup(b, (size_t)(e - b));
}

/* args is the top-level arguments of the call whose "(" is at open,
 * trimmed. */
static strvec args_of(const char *open)
{
	strvec out = {0};
	int depth = 0;
	const char *start = open + 1;
	for (const char *c = open; *c; c++) {
		if (*c == '(') {
			depth++;
		} else if (*c == ')' || (*c == ',' && depth == 1)) {
			if (*c == ')' && --depth > 0)
				continue;
			const char *b = start, *e = c;
			while (b < e && isspace((unsigned char)*b))
				b++;
			while (e > b && isspace((unsigned char)e[-1]))
				e--;
			char *a = xstrndup(b, (size_t)(e - b));
			strvec_push(&out, a);
			free(a);
			start = c + 1;
			if (*c == ')')
				break;
		}
	}
	return out;
}

/* idents is every identifier in s. */
static strvec idents(const char *s)
{
	strvec out = {0};
	for (const char *c = s; *c;) {
		if (ident_char(*c) && !isdigit((unsigned char)*c)) {
			const char *b = c;
			while (ident_char(*c))
				c++;
			char *id = xstrndup(b, (size_t)(c - b));
			strvec_push(&out, id);
			free(id);
		} else {
			c++;
		}
	}
	return out;
}

static bool in_list(const char *s, const char *const *list, size_t n)
{
	for (size_t i = 0; i < n; i++)
		if (strcmp(s, list[i]) == 0)
			return true;
	return false;
}

/* What may be called, and what may not. A name not listed under a module
 * that has a list is refused, so a new call is looked at before it's
 * allowed. */

/* Calls that write data, metadata, attributes or names, make something, or
 * start a process, whether called directly or through a struct's field. */
static const char *const writers[] = {
    "unlink",      "unlinkat",     "rmdir",        "rename",       "renameat",    "renameatx_np", "renamex_np",
    "remove",      "chmod",        "fchmod",       "fchmodat",     "lchmod",      "chown",        "fchown",
    "lchown",      "fchownat",     "utime",        "utimes",       "futimes",     "lutimes",      "utimensat",
    "futimens",    "chflags",      "fchflags",     "lchflags",     "setxattr",    "lsetxattr",    "fsetxattr",
    "removexattr", "lremovexattr", "fremovexattr", "mkdir",        "mkdirat",     "mkfifo",       "mknod",
    "link",        "linkat",       "symlink",      "symlinkat",    "truncate",    "ftruncate",    "creat",
    "mkstemp",     "mkostemp",     "mkdtemp",      "tmpfile",      "write",       "pwrite",       "writev",
    "pwritev",     "write_all",    "dprintf_all",  "fopen",        "freopen",     "fdopen",       "dup",
    "dup2",        "dup3",         "syscall",      "system",       "popen",       "fork",         "vfork",
    "execv",       "execvp",       "execve",       "execl",        "execlp",      "posix_spawn",  "posix_spawnp",
    "clonefile",   "copyfile",     "fcopyfile",    "exchangedata", "setattrlist", "fsetattrlist", "tag_add",
    "tag_remove",  "copier_new"};

/* Names that reach stdout or stderr. */
static const char *const std_names[] = {"stdout", "stderr", "STDOUT_FILENO", "STDERR_FILENO"};
static const char *const printers[] = {"printf", "vprintf", "puts",  "putchar", "perror", "fprintf",
                                       "vfprintf", "fputs",  "fputc", "fwrite",  "dprintf", "vdprintf"};

/* src/xattr: names listed and records removed; a value is never read
 * (7.4), and nothing is set. */
static const char *const xattr_allowed[] = {"xattr_list", "xattr_remove", "xattr_not_supported", "xattr_is_missing"};
/* src/plan: the walk and the inside check. */
static const char *const plan_allowed[] = {"plan_walkfs", "plan_under"};
/* The flags a read-only open may carry. */
static const char *const read_only_flags[] = {"O_RDONLY", "O_NOFOLLOW", "O_CLOEXEC", "O_DIRECTORY", "O_NONBLOCK"};
static const char *const write_flags[] = {"O_WRONLY", "O_RDWR", "O_CREAT", "O_TRUNC", "O_APPEND", "O_EXCL"};
/* Includes that have no place here. */
static const struct {
	const char *inc, *why;
} bad_includes[] = {
    {"<spawn.h>", "starts a helper (10.8)"},
    {"<copyfile.h>", "copies files"},
    {"\"copier/", "is copy mode's"},
    {"\"tag/", "writes Finder tags"},
};

/* the seam's call that opens a file to read its data (7.5). */
#define SEAM_OPEN_FILE "open_file"
/* the one function that may open a file for writing. */
#define OPENER "create_error_file"

/* check_source returns every forbidden call in one file, as "file:line:
 * why", and whether it saw create_error_file's open. */
static strvec check_source(const char *name, const char *src, bool *opener)
{
	strvec problems = {0};
	*opener = false;
	char *code = blank(src);
#define BAD(p, ...)                                                                                                    \
	do {                                                                                                               \
		char *m_ = xasprintf(__VA_ARGS__);                                                                             \
		char *l_ = xasprintf("%s:%d: %s", name, line_of(code, p), m_);                                                 \
		strvec_push(&problems, l_);                                                                                    \
		free(m_);                                                                                                      \
		free(l_);                                                                                                      \
	} while (0)
	/* Includes, from the raw text (their names are literals). */
	for (const char *l = src; l != NULL && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL) {
		const char *nl = strchr(l, '\n');
		size_t len = nl ? (size_t)(nl - l) : strlen(l);
		char *line = xstrndup(l, len);
		const char *t = line;
		while (*t == ' ' || *t == '\t')
			t++;
		if (str_has_prefix(t, "#include"))
			for (size_t k = 0; k < QC_LEN(bad_includes); k++)
				if (strstr(t, bad_includes[k].inc) != NULL)
					BAD(code + (l - src), "includes %s, which %s", bad_includes[k].inc, bad_includes[k].why);
		free(line);
	}
	for (const char *c = code; *c;) {
		if (!ident_char(*c) || isdigit((unsigned char)*c) || (c > code && ident_char(c[-1]))) {
			c++;
			continue;
		}
		const char *b = c;
		while (ident_char(*c))
			c++;
		char *id = xstrndup(b, (size_t)(c - b));
		const char *after = c;
		while (*after == ' ' || *after == '\t' || *after == '\n')
			after++;
		bool call = *after == '(';
		bool field = (b > code && b[-1] == '.') || (b > code + 1 && b[-1] == '>' && b[-2] == '-');
		if (in_list(id, std_names, QC_LEN(std_names)))
			BAD(b, "names %s: this mode shows things on the terminal only (7.8)", id);
		if (call && in_list(id, printers, QC_LEN(printers)))
			BAD(b, "calls %s, which writes on stdout or stderr (7.8)", id);
		if (call && in_list(id, writers, QC_LEN(writers)))
			BAD(b, "calls %s, which writes or starts something", id);
		if (call && field && strcmp(id, SEAM_OPEN_FILE) == 0)
			BAD(b, "calls the seam's %s, which would read file data (7.5)", id);
		if (call && !field && str_has_prefix(id, "xattr_") && !in_list(id, xattr_allowed, QC_LEN(xattr_allowed)))
			BAD(b, "calls %s: only xattr_list and xattr_remove are allowed (7.4: no value is read, nothing is set)", id);
		if (call && !field && str_has_prefix(id, "plan_") && !in_list(id, plan_allowed, QC_LEN(plan_allowed)))
			BAD(b, "calls %s, not known to be read-only: look at it and add it to the list", id);
		bool flag = in_list(id, write_flags, QC_LEN(write_flags));
		bool opens = call && !field && (strcmp(id, "open") == 0 || strcmp(id, "openat") == 0);
		char *fn = flag || opens ? func_at(code, b) : NULL;
		if (flag && strcmp(fn, OPENER) != 0)
			BAD(b, "%s uses %s, outside %s", fn, id, OPENER);
		if (opens) {
			strvec a = args_of(after);
			size_t fi = strcmp(id, "open") == 0 ? 1 : 2;
			strvec flags = fi < a.n ? idents(a.v[fi]) : (strvec){0};
			if (strcmp(fn, OPENER) == 0) {
				*opener = true;
				const char *need[] = {"O_CREAT", "O_EXCL", "O_NOFOLLOW"};
				for (size_t k = 0; k < QC_LEN(need); k++) {
					bool has = false;
					for (size_t j = 0; j < flags.n; j++)
						has = has || strcmp(flags.v[j], need[k]) == 0;
					if (!has)
						BAD(b, "the error file's open lacks %s: it must be exclusive and never through a symlink", need[k]);
				}
			} else {
				/* only read-only flag constants joined by |, outside the opener */
				bool ro = fi < a.n && flags.n > 0;
				for (size_t j = 0; j < flags.n; j++)
					ro = ro && in_list(flags.v[j], read_only_flags, QC_LEN(read_only_flags));
				for (const char *k = fi < a.n ? a.v[fi] : ""; *k; k++)
					ro = ro && (ident_char(*k) || *k == '|' || *k == ' ' || *k == '(' || *k == ')');
				if (!ro)
					BAD(b, "calls %s with flags that aren't a read-only constant, outside %s", id, OPENER);
			}
			strvec_free(&flags);
			strvec_free(&a);
		}
		free(fn);
		free(id);
	}
#undef BAD
	free(code);
	return problems;
}

/* source_writes_only_removals: the module's only writing calls are
 * xattr_remove and the error file's one open in create_error_file. */
TEST(source_writes_only_removals)
{
	char *dir = P("%s/src/cleanup", t_repo());
	DIR *d = opendir(dir);
	REQUIRE(d != NULL, "can't list src/cleanup");
	int checked = 0;
	bool saw_opener = false;
	struct dirent *de;
	while ((de = readdir(d)) != NULL) {
		if (!str_has_suffix(de->d_name, ".c"))
			continue;
		char *p = P("%s/%s", dir, de->d_name);
		char *src = t_read_file(p, NULL);
		REQUIRE(src != NULL, "can't read %s", de->d_name);
		char *name = P("src/cleanup/%s", de->d_name);
		bool opener;
		strvec problems = check_source(name, src, &opener);
		for (size_t i = 0; i < problems.n; i++)
			CHECK(false, "%s", problems.v[i]);
		saw_opener = saw_opener || opener;
		checked++;
		strvec_free(&problems);
		free(name);
		free(src);
		free(p);
	}
	closedir(d);
	REQUIRE(checked > 0, "no source files to check");
	CHECK(saw_opener, "no open in create_error_file: where is the error file made?");
}

/* source_check_catches: the check's own test: a source with every kind of
 * forbidden call is caught line by line, and the allowed ones aren't. */
TEST(source_check_catches)
{
	static const char src[] =
	    "#include \"cleanup/cleanup.h\"\n"
	    "#include \"copier/copier.h\" // BAD\n"
	    "#include \"tag/tag.h\" // BAD\n"
	    "#include \"xattr/xattr.h\"\n"
	    "#include <spawn.h> // BAD\n"
	    "#include <fcntl.h>\n"
	    "\n"
	    "static void bad(const char *p, int fd, int flags, scan_fs *fs)\n"
	    "{\n"
	    "\txattr_set(p, \"user.x\", NULL, 0, NULL); // BAD\n"
	    "\txattr_get(p, \"user.x\", NULL, NULL); // BAD\n"
	    "\txattr_copy(p, p, NULL, NULL, NULL); // BAD\n"
	    "\tremove(p); // BAD\n"
	    "\tunlink(p); // BAD\n"
	    "\trmdir(p); // BAD\n"
	    "\trename(p, p); // BAD\n"
	    "\tchmod(p, 0); // BAD\n"
	    "\tutimes(p, NULL); // BAD\n"
	    "\tchown(p, 0, 0); // BAD\n"
	    "\tlchown(p, 0, 0); // BAD\n"
	    "\ttruncate(p, 0); // BAD\n"
	    "\tlink(p, p); // BAD\n"
	    "\tsymlink(p, p); // BAD\n"
	    "\tcreat(p, 0); // BAD\n"
	    "\tmkstemp(p); // BAD\n"
	    "\tmkdir(p, 0); // BAD\n"
	    "\tmkdtemp(p); // BAD\n"
	    "\tfopen(p, \"w\"); // BAD\n"
	    "\topen(p, O_WRONLY); // BAD\n"
	    "\topen(p, O_RDONLY | O_APPEND); // BAD\n"
	    "\topen(p, flags); // BAD\n"
	    "\tchflags(p, 0); // BAD\n"
	    "\tsetxattr(p, \"x\", NULL, 0, 0, 0); // BAD\n"
	    "\tremovexattr(p, \"x\", 0); // BAD\n"
	    "\tsyscall(0); // BAD\n"
	    "\tfchmod(fd, 0); // BAD\n"
	    "\tftruncate(fd, 0); // BAD\n"
	    "\twrite(fd, p, 1); // BAD\n"
	    "\twrite_all(fd, p, 1); // BAD\n"
	    "\tposix_spawn(NULL, p, NULL, NULL, NULL, NULL); // BAD\n"
	    "\tsystem(\"smartctl\"); // BAD\n"
	    "\tprintf(\"x\"); // BAD\n"
	    "\tfprintf(stderr, \"x\"); // BAD\n"
	    "\tfs->open_file(fs->ctx, p, 0, NULL); // BAD\n"
	    "\tplan_walk(NULL, NULL, 0, NULL, NULL, NULL); // BAD\n"
	    "\ttag_add(p, NULL); // BAD\n"
	    "}\n"
	    "\n"
	    "static int create_error_file(const char *p)\n"
	    "{\n"
	    "\treturn open(p, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);\n"
	    "}\n"
	    "\n"
	    "static void good(const char *p, scan_fs *fs)\n"
	    "{\n"
	    "\topen(p, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);\n"
	    "\txattr_list(p, NULL, NULL);\n"
	    "\txattr_remove(p, \"user.qrux.revfs.v\", NULL);\n"
	    "\tlstat(p, NULL);\n"
	    "\tgetcwd(NULL, 0);\n"
	    "\txasprintf(\"%s printf(stdout) remove(p)\", p);\n"
	    "\tplan_under(p, NULL);\n"
	    "\tfs->lstat(fs->ctx, p, NULL, NULL);\n"
	    "\tsnprintf(NULL, 0, \"%s\", p); /* write(1, p, 1) in a comment */\n"
	    "}\n";
	bool opener;
	strvec problems = check_source("x.c", src, &opener);
	CHECK(opener, "the check didn't see create_error_file's open");
	VEC(bool) caught = {0};
	for (size_t i = 0; i < problems.n; i++) {
		/* "x.c:LINE: ..." */
		int n = atoi(strchr(problems.v[i], ':') + 1);
		while (caught.n <= (size_t)n)
			vec_push(&caught, false);
		caught.v[n] = true;
	}
	int n = 1;
	for (const char *l = src; *l; n++) {
		const char *nl = strchr(l, '\n');
		char *line = xstrndup(l, nl ? (size_t)(nl - l) : strlen(l));
		bool bad = has_text(line, "// BAD");
		bool got = (size_t)n < caught.n && caught.v[n];
		CHECK(!bad || got, "line %d not caught: %s", n, line);
		CHECK(bad || !got, "line %d caught but allowed: %s", n, line);
		free(line);
		l = nl ? nl + 1 : l + strlen(l);
	}
	vec_free(&caught);
	strvec_free(&problems);
}
