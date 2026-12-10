/* test_source.c: Go's source_test.go (10.4), whose go/ast checks become
 * scans of the C sources (comments and string literals blanked first): the
 * scan and the dispatcher name no call that writes, open nothing for
 * writing but the scan's create_output, include no copier, tag or xattr
 * writer, read no attribute's value, and touch neither stdout nor stderr.
 * Across src/ (but src/cmd, the command's own), nothing names stdout, and
 * only base's fatal path names stderr: the library's share of "only
 * toStdout writes stdout and only refuse writes stderr" (the command's port
 * checks its own). */
#include "helpers.h"

#include <ctype.h>
#include <dirent.h>

typedef struct {
	char *path; /* repo-relative */
	char *raw;  /* as written */
	char *code; /* comments and string and character literals blanked */
} source;

typedef VEC(source) sources;

/* blank keeps the shape of s (lines and offsets) with comments and literals
 * turned into spaces. */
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
			while (j < n && s[j] != q) {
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

static void load_dir(sources *out, const char *rel)
{
	char *dir = P("%s/%s", t_repo(), rel);
	DIR *d = opendir(dir);
	REQUIRE(d != NULL, "can't list %s", rel);
	struct dirent *de;
	while ((de = readdir(d)) != NULL) {
		size_t n = strlen(de->d_name);
		if (n < 3 || strcmp(de->d_name + n - 2, ".c") != 0)
			continue;
		char *p = P("%s/%s", dir, de->d_name);
		source s = {P("%s/%s", rel, de->d_name), t_read_file(p, NULL), NULL};
		REQUIRE(s.raw != NULL, "can't read %s", s.path);
		s.code = blank(s.raw);
		vec_push(out, s);
		free(p);
	}
	closedir(d);
	free(dir);
}

static void load_tree(sources *out, const char *rel)
{
	load_dir(out, rel);
	char *dir = P("%s/%s", t_repo(), rel);
	DIR *d = opendir(dir);
	struct dirent *de;
	while (d != NULL && (de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		char *sub = P("%s/%s", rel, de->d_name);
		char *full = P("%s/%s", t_repo(), sub);
		struct stat st;
		if (stat(full, &st) == 0 && S_ISDIR(st.st_mode) && strcmp(sub, "src/cmd") != 0)
			load_tree(out, sub);
		free(sub);
		free(full);
	}
	if (d)
		closedir(d);
	free(dir);
}

static void free_sources(sources *ss)
{
	for (size_t i = 0; i < ss->n; i++) {
		free(ss->v[i].path);
		free(ss->v[i].raw);
		free(ss->v[i].code);
	}
	vec_free(ss);
}

static bool ident_char(char c) { return isalnum((unsigned char)c) || c == '_'; }

/* find_ident is the next place name stands as a whole identifier in code,
 * from p (NULL: none). */
static const char *find_ident(const char *code, const char *p, const char *name)
{
	size_t n = strlen(name);
	for (; (p = strstr(p, name)) != NULL; p++)
		if ((p == code || !ident_char(p[-1])) && !ident_char(p[n]))
			return p;
	return NULL;
}

/* called: the identifier at p is followed by "(" (a call). */
static bool called(const char *p, const char *name)
{
	p += strlen(name);
	while (*p == ' ' || *p == '\t' || *p == '\n')
		p++;
	return *p == '(';
}

static int line_of(const char *code, const char *p)
{
	int l = 1;
	for (const char *c = code; c < p; c++)
		l += *c == '\n';
	return l;
}

/* func_at is the name of the function whose body holds p: the last
 * identifier before "(" on the most recent line that starts in column 0
 * with a letter and isn't a preprocessor line (the style every file here
 * uses for function definitions). */
static char *func_at(const char *code, const char *p)
{
	const char *best = NULL;
	for (const char *l = code; l < p; l++)
		if ((l == code || l[-1] == '\n') && (isalpha((unsigned char)*l) || *l == '_') && strchr(l, '(') != NULL &&
		    (strchr(l, '\n') == NULL || strchr(l, '(') < strchr(l, '\n')))
			best = l;
	if (best == NULL)
		return xstrdup("");
	const char *paren = strchr(best, '(');
	const char *e = paren;
	while (e > best && !ident_char(e[-1]))
		e--;
	const char *b = e;
	while (b > best && ident_char(b[-1]))
		b--;
	return xstrndup(b, (size_t)(e - b));
}

/* The calls that write (10.4): to files, to metadata, to attributes; and
 * running anything. */
static const char *const writing_calls[] = {
    "unlink",     "unlinkat",     "rmdir",       "rename",       "renameat",  "renamex_np", "remove",   "chmod",
    "fchmod",     "fchmodat",     "lchmod",      "chown",        "fchown",    "lchown",     "fchownat", "utimes",
    "futimes",    "lutimes",      "utimensat",   "futimens",     "utime",     "chflags",    "fchflags", "lchflags",
    "setxattr",   "fsetxattr",    "removexattr", "fremovexattr", "mkdir",     "mkdirat",    "mkfifo",   "mknod",
    "link",       "linkat",       "symlink",     "symlinkat",    "truncate",  "ftruncate",  "creat",    "mkstemp",
    "mkdtemp",    "tmpfile",      "extent_path", "xattr_set",    "xattr_remove", "xattr_copy", "xattr_fset", "tag_add", "tag_remove",
    "system",     "popen",        "fork",        "execv",        "execvp",    "execve",     "posix_spawn", "posix_spawnp",
    "clonefile",  "copyfile",     "fcopyfile",   "setattrlist",  "fsetattrlist"};

/* The names that reach stdout or stderr. */
static const char *const std_names[] = {"stdout", "stderr", "STDOUT_FILENO", "STDERR_FILENO", "printf",
                                        "vprintf", "puts",   "putchar",       "perror",        "fprintf",
                                        "vfprintf", "fputs", "fputc",         "fwrite",        "dprintf"};

static const char *const write_flags[] = {"O_WRONLY", "O_RDWR", "O_CREAT", "O_TRUNC", "O_APPEND"};

/* check_sources fails on any write in a module's sources: a banned include,
 * a writing call, an open flag that isn't read-only (outside the functions
 * allowed to create outputs), or stdout or stderr named. */
static void check_sources(const sources *ss, const char *const *banned_includes, size_t nb, const char *allow_open)
{
	for (size_t i = 0; i < ss->n; i++) {
		const source *s = &ss->v[i];
		/* qclone 9.1 W2: --record-hashes's record.c reads and writes the
		 * hash record and nothing else; record_writes checks it alone. */
		if (str_has_suffix(s->path, "src/scan/record.c"))
			continue;
		for (size_t k = 0; k < nb; k++) {
			char *inc = P("#include \"%s", banned_includes[k]);
			CHECK(!has_text(s->raw, inc), "%s includes %s", s->path, banned_includes[k]);
			free(inc);
		}
		for (size_t k = 0; k < QC_LEN(writing_calls); k++)
			for (const char *p = s->code; (p = find_ident(s->code, p, writing_calls[k])) != NULL; p++)
				CHECK(!called(p, writing_calls[k]) || p[-1] == '.' || (p > s->code + 1 && p[-1] == '>'),
				      "%s:%d calls %s", s->path, line_of(s->code, p), writing_calls[k]);
		for (size_t k = 0; k < QC_LEN(std_names); k++)
			for (const char *p = s->code; (p = find_ident(s->code, p, std_names[k])) != NULL; p++)
				CHECK(false, "%s:%d names %s", s->path, line_of(s->code, p), std_names[k]);
		for (size_t k = 0; k < QC_LEN(write_flags); k++)
			for (const char *p = s->code; (p = find_ident(s->code, p, write_flags[k])) != NULL; p++) {
				char *fn = func_at(s->code, p);
				CHECK(allow_open != NULL && strcmp(fn, allow_open) == 0, "%s:%d: %s opens with %s", s->path,
				      line_of(s->code, p), fn, write_flags[k]);
				free(fn);
			}
		/* fopen only to read. */
		for (const char *p = s->raw; (p = strstr(p, "fopen(")) != NULL; p++) {
			const char *comma = strchr(p, ',');
			CHECK(comma != NULL && str_has_prefix(comma, ", \"r"), "%s: an fopen that isn't for reading", s->path);
		}
	}
}

/* source_read_only: the scan's source (10.4): no copier, tag, xattr writer
 * or cleanup; no writing call; no open for writing but create_output's; no
 * removal; nothing to stdout or stderr. The dispatcher writes nothing at
 * all. */
TEST(source_read_only)
{
	sources scan_src = {0}, disp = {0};
	load_dir(&scan_src, "src/scan");
	load_dir(&disp, "src/dispatch");
	REQUIRE(scan_src.n > 10 && disp.n > 2, "the sources weren't found");
	const char *banned[] = {"copier/", "tag/", "xattr/xattr.h", "cleanup/"};
	check_sources(&scan_src, banned, QC_LEN(banned), "scan_create_output");
	const char *banned_d[] = {"xattr/", "tag/", "copier/"};
	check_sources(&disp, banned_d, QC_LEN(banned_d), NULL);
	/* The scan names only listxattr: no get, set or remove of an
	 * attribute. */
	const char *allowed[] = {"xattrnames_list", "xattrnames_not_supported", "list_xattr", "os_list_xattr",
	                         "r_list_xattr", "get_xattr", "scan_os_get_xattr"};
	for (size_t i = 0; i < scan_src.n; i++) {
		const char *code = scan_src.v[i].code;
		if (str_has_suffix(scan_src.v[i].path, "src/scan/record.c"))
			continue; /* record_writes */
		for (const char *p = code; (p = strstr(p, "xattr")) != NULL; p++) {
			const char *b = p, *e = p;
			while (b > code && ident_char(b[-1]))
				b--;
			while (ident_char(*e))
				e++;
			char *id = xstrndup(b, (size_t)(e - b));
			const char *after = e;
			while (*after == ' ')
				after++;
			if (*after == '(') {
				bool fine = false;
				for (size_t k = 0; k < QC_LEN(allowed) && !fine; k++)
					fine = strcmp(id, allowed[k]) == 0;
				CHECK(fine, "%s:%d calls %s", scan_src.v[i].path, line_of(code, p), id);
			}
			p = e - 1;
			free(id);
		}
	}
	/* create_output opens exclusively, never through a link. */
	bool found = false;
	for (size_t i = 0; i < scan_src.n; i++) {
		const char *code = scan_src.v[i].code;
		for (const char *p = code; (p = find_ident(code, p, "open")) != NULL; p++) {
			char *fn = func_at(code, p);
			if (strcmp(fn, "scan_create_output") == 0 && called(p, "open")) {
				const char *end = strchr(p, ';');
				char *call = xstrndup(p, (size_t)(end - p));
				const char *need[] = {"O_CREAT", "O_EXCL", "O_NOFOLLOW"};
				for (size_t k = 0; k < QC_LEN(need); k++)
					CHECK(find_ident(call, call, need[k]) != NULL, "create_output's open lacks %s", need[k]);
				free(call);
				found = true;
			}
			free(fn);
		}
	}
	CHECK(found, "create_output doesn't open anything");
	free_sources(&scan_src);
	free_sources(&disp);
}

/* source_std_streams: across src/ (but src/cmd), nothing names stdout, and
 * only base's qc_fatal names stderr. */
/* record_writes: --record-hashes's one writer (qclone 9.1 W2). src/scan/
 * record.c makes exactly one writing call, xattr_fset of the hash record's
 * attribute, and no other: no other attribute, no open for writing, nothing
 * to stdout or stderr, no copier, tag or cleanup. */
TEST(record_writes)
{
	sources all = {0};
	load_dir(&all, "src/scan");
	const source *rec = NULL;
	for (size_t i = 0; i < all.n; i++)
		if (str_has_suffix(all.v[i].path, "src/scan/record.c"))
			rec = &all.v[i];
	REQUIRE(rec != NULL, "src/scan/record.c wasn't found");
	const char *banned[] = {"copier/", "tag/", "cleanup/"};
	for (size_t k = 0; k < QC_LEN(banned); k++) {
		char *inc = P("#include \"%s", banned[k]);
		CHECK(!has_text(rec->raw, inc), "record.c includes %s", banned[k]);
		free(inc);
	}
	int writes = 0;
	for (size_t k = 0; k < QC_LEN(writing_calls); k++)
		for (const char *p = rec->code; (p = find_ident(rec->code, p, writing_calls[k])) != NULL; p++) {
			if (!called(p, writing_calls[k]))
				continue;
			bool ok = strcmp(writing_calls[k], "xattr_fset") == 0;
			CHECK(ok, "record.c:%d calls %s", line_of(rec->code, p), writing_calls[k]);
			if (ok) {
				writes++;
				CHECK(str_has_prefix(rec->raw + (p - rec->code), "xattr_fset(fd, HASHREC_ATTR,"),
				      "record.c:%d: xattr_fset writes something other than the hash record", line_of(rec->code, p));
			}
		}
	CHECK(writes == 1, "record.c writes in %d places; want 1", writes);
	for (size_t k = 0; k < QC_LEN(std_names); k++)
		for (const char *p = rec->code; (p = find_ident(rec->code, p, std_names[k])) != NULL; p++)
			CHECK(false, "record.c:%d names %s", line_of(rec->code, p), std_names[k]);
	for (size_t k = 0; k < QC_LEN(write_flags); k++)
		CHECK(find_ident(rec->code, rec->code, write_flags[k]) == NULL, "record.c names %s", write_flags[k]);
	/* Its attribute calls: get one, set one, and tell why one isn't there. */
	const char *allowed[] = {"xattr_get", "xattr_fset", "xattr_is_missing", "xattr_not_supported", "get_xattr",
	                         "scan_os_get_xattr"};
	for (const char *p = rec->code; (p = strstr(p, "xattr")) != NULL; p++) {
		const char *b = p, *e = p;
		while (b > rec->code && ident_char(b[-1]))
			b--;
		while (ident_char(*e))
			e++;
		char *id = xstrndup(b, (size_t)(e - b));
		const char *after = e;
		while (*after == ' ')
			after++;
		if (*after == '(') {
			bool fine = false;
			for (size_t k = 0; k < QC_LEN(allowed) && !fine; k++)
				fine = strcmp(id, allowed[k]) == 0;
			CHECK(fine, "record.c:%d calls %s", line_of(rec->code, p), id);
		}
		p = e - 1;
		free(id);
	}
}

TEST(source_std_streams)
{
	sources all = {0};
	load_tree(&all, "src");
	REQUIRE(all.n > 20, "the sources weren't found");
	for (size_t i = 0; i < all.n; i++) {
		const source *s = &all.v[i];
		const char *outs[] = {"stdout", "STDOUT_FILENO"};
		for (size_t k = 0; k < QC_LEN(outs); k++)
			for (const char *p = s->code; (p = find_ident(s->code, p, outs[k])) != NULL; p++)
				CHECK(false, "%s:%d names %s", s->path, line_of(s->code, p), outs[k]);
		const char *errs[] = {"stderr", "STDERR_FILENO"};
		for (size_t k = 0; k < QC_LEN(errs); k++)
			for (const char *p = s->code; (p = find_ident(s->code, p, errs[k])) != NULL; p++) {
				char *fn = func_at(s->code, p);
				CHECK(strcmp(s->path, "src/base/base.c") == 0 && strcmp(fn, "qc_fatal") == 0, "%s:%d: %s names %s",
				      s->path, line_of(s->code, p), fn, errs[k]);
				free(fn);
			}
	}
	free_sources(&all);
}
