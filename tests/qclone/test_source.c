/* The output-channel source check (spec qclone-v7.3 10.4's last sentence,
 * as amended by Q; Go's source_test.go): in src/ (src/cmd/mkdemo aside, a
 * separate tool), nothing names stdout but the function that prints --help
 * and --version (to_stdout, src/cmd/qclone/out.c), and nothing names stderr
 * but the refusal printer (refuse, the same file), the crash handler
 * (src/cmd/qclone/crash.c) and base.c's qc_fatal. Go's version walked the
 * syntax trees with go/ast; this one reads the C source as tokens, comments
 * and string literals dropped, and counts as naming a stream: the stream
 * itself (stdout, stderr), its descriptor's name (STDOUT_FILENO,
 * STDERR_FILENO) or number given to write, write_all, dprintf or
 * dprintf_all, and the calls that write it implicitly (printf, vprintf,
 * puts, putchar; perror, psignal, err, errx, warn, warnx and their v
 * forms). */
#include "helpers.h"

#include <ftw.h>

typedef struct {
	int line;
	char *what;
} violation;
typedef VEC(violation) violations;

/* allowed says whether fn in file (repo-relative) may name stream ("stdout"
 * or "stderr"). */
static bool allowed(const char *file, const char *fn, const char *stream)
{
	if (strcmp(stream, "stdout") == 0)
		return strcmp(file, "src/cmd/qclone/out.c") == 0 && strcmp(fn, "to_stdout") == 0;
	if (strcmp(file, "src/cmd/qclone/out.c") == 0 && strcmp(fn, "refuse") == 0)
		return true;
	if (strcmp(file, "src/cmd/qclone/crash.c") == 0 && fn[0] != 0)
		return true;
	return strcmp(file, "src/base/base.c") == 0 && strcmp(fn, "qc_fatal") == 0;
}

/* stream_of is the stream an identifier names by itself, or NULL. */
static const char *stream_of(const char *id, bool called)
{
	static const char *const out_names[] = {"stdout", "STDOUT_FILENO"};
	static const char *const out_calls[] = {"printf", "vprintf", "puts", "putchar"};
	static const char *const err_names[] = {"stderr", "STDERR_FILENO"};
	static const char *const err_calls[] = {"perror", "psignal", "psiginfo", "err",  "errx",  "warn",
	                                        "warnx",  "verr",    "verrx",    "vwarn", "vwarnx"};
	for (size_t i = 0; i < QC_LEN(out_names); i++)
		if (strcmp(id, out_names[i]) == 0)
			return "stdout";
	for (size_t i = 0; i < QC_LEN(err_names); i++)
		if (strcmp(id, err_names[i]) == 0)
			return "stderr";
	for (size_t i = 0; called && i < QC_LEN(out_calls); i++)
		if (strcmp(id, out_calls[i]) == 0)
			return "stdout";
	for (size_t i = 0; called && i < QC_LEN(err_calls); i++)
		if (strcmp(id, err_calls[i]) == 0)
			return "stderr";
	return NULL;
}

/* A token: an identifier, a number, or one punctuation character. */
typedef struct {
	char kind; /* 'i' identifier, 'n' number, 'p' punctuation */
	char text[128];
	int line;
	bool pp; /* inside a preprocessor directive */
} token;
typedef VEC(token) tokens;

static tokens lex(const char *s)
{
	tokens out = {0};
	int line = 1;
	bool pp = false, line_start = true;
	for (size_t i = 0; s[i];) {
		char c = s[i];
		if (c == '\n') {
			if (!(i > 0 && s[i - 1] == '\\'))
				pp = false;
			line++;
			line_start = true;
			i++;
			continue;
		}
		if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v' || c == '\\') {
			i++;
			continue;
		}
		if (c == '/' && s[i + 1] == '/') {
			while (s[i] && s[i] != '\n')
				i++;
			continue;
		}
		if (c == '/' && s[i + 1] == '*') {
			for (i += 2; s[i] && !(s[i] == '*' && s[i + 1] == '/'); i++)
				line += s[i] == '\n';
			if (s[i])
				i += 2;
			continue;
		}
		if (c == '"' || c == '\'') {
			for (i++; s[i] && s[i] != c; i++) {
				if (s[i] == '\\' && s[i + 1])
					i++;
				line += s[i] == '\n';
			}
			if (s[i])
				i++;
			token t = {'p', "\"", line, pp};
			vec_push(&out, t);
			line_start = false;
			continue;
		}
		if (c == '#' && line_start) {
			pp = true;
			i++;
			continue;
		}
		line_start = false;
		token t = {0};
		t.line = line;
		t.pp = pp;
		size_t n = 0;
		if (c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
			t.kind = 'i';
			while (s[i] == '_' || (s[i] >= 'a' && s[i] <= 'z') || (s[i] >= 'A' && s[i] <= 'Z') ||
			       (s[i] >= '0' && s[i] <= '9')) {
				if (n < sizeof t.text - 1)
					t.text[n++] = s[i];
				i++;
			}
		} else if (c >= '0' && c <= '9') {
			t.kind = 'n';
			while ((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'z') || (s[i] >= 'A' && s[i] <= 'Z') ||
			       s[i] == '.' || s[i] == '_') {
				if (n < sizeof t.text - 1)
					t.text[n++] = s[i];
				i++;
			}
		} else {
			t.kind = 'p';
			t.text[n++] = c;
			i++;
		}
		t.text[n] = 0;
		vec_push(&out, t);
	}
	return out;
}

static bool is(const token *t, const char *text) { return strcmp(t->text, text) == 0; }

/* check_channels lists every place in src (the file named file, repo
 * relative) that names stdout or stderr outside the function allowed for
 * it. */
static violations check_channels(const char *file, const char *src)
{
	violations out = {0};
	tokens tk = lex(src);
	int depth = 0, paren = 0;
	char cand[128] = "", fn[128] = "";
	for (size_t i = 0; i < tk.n; i++) {
		token *t = &tk.v[i];
		if (!t->pp && t->kind == 'p') {
			if (is(t, "(")) {
				if (depth == 0 && paren == 0 && i > 0 && tk.v[i - 1].kind == 'i' &&
				    !str_has_prefix(tk.v[i - 1].text, "__attribute__") && !str_has_prefix(tk.v[i - 1].text, "__asm"))
					snprintf(cand, sizeof cand, "%s", tk.v[i - 1].text);
				paren++;
			} else if (is(t, ")")) {
				paren--;
			} else if (is(t, "{")) {
				if (depth == 0)
					snprintf(fn, sizeof fn, "%s", i > 0 && is(&tk.v[i - 1], ")") ? cand : "");
				depth++;
			} else if (is(t, "}")) {
				if (--depth == 0)
					fn[0] = 0;
			} else if (is(t, ";") && depth == 0) {
				cand[0] = 0;
			}
			continue;
		}
		if (t->kind != 'i')
			continue;
		bool member = i > 0 && (is(&tk.v[i - 1], ".") || (is(&tk.v[i - 1], ">") && i > 1 && is(&tk.v[i - 2], "-")));
		bool called = i + 1 < tk.n && is(&tk.v[i + 1], "(");
		const char *stream = member ? NULL : stream_of(t->text, called);
		/* a descriptor by number: write(1, ...), dprintf_all(2, ...) */
		if (stream == NULL && called && !member && i + 3 < tk.n && tk.v[i + 2].kind == 'n' && is(&tk.v[i + 3], ",") &&
		    (is(t, "write") || is(t, "write_all") || is(t, "dprintf") || is(t, "dprintf_all")))
			stream = is(&tk.v[i + 2], "1") ? "stdout" : is(&tk.v[i + 2], "2") ? "stderr" : NULL;
		if (stream == NULL)
			continue;
		const char *where = t->pp ? "" : fn;
		if (!allowed(file, where, stream)) {
			violation v = {t->line, xasprintf("%s names %s %s%s", t->text, stream, where[0] ? "in " : "outside any function",
			                                  where)};
			vec_push(&out, v);
		}
	}
	vec_free(&tk);
	return out;
}

static strvec files;

static int add_file(const char *p, const struct stat *st, int flag, struct FTW *f)
{
	(void)st;
	(void)f;
	if (flag == FTW_F && str_has_suffix(p, ".c") && strstr(p, "/src/cmd/mkdemo/") == NULL)
		strvec_push(&files, p);
	return 0;
}

/* source_output_channels checks every C source file of qclone's. */
TEST(source_output_channels)
{
	char *src = P("%s/src", t_repo());
	files = (strvec){0};
	nftw(src, add_file, 32, FTW_PHYS);
	REQUIRE(files.n >= 10, "found only %zu source files; the walk went wrong", files.n);
	size_t base = strlen(t_repo()) + 1;
	bool saw_out = false;
	for (size_t i = 0; i < files.n; i++) {
		char *text = t_read_file(files.v[i], NULL);
		REQUIRE(text != NULL, "can't read %s", files.v[i]);
		const char *rel = files.v[i] + base;
		saw_out = saw_out || strcmp(rel, "src/cmd/qclone/out.c") == 0;
		violations v = check_channels(rel, text);
		for (size_t k = 0; k < v.n; k++)
			t_fail(__FILE__, __LINE__, "%s:%d: %s", rel, v.v[k].line, v.v[k].what);
		free(text);
	}
	CHECK(saw_out, "the walk didn't find src/cmd/qclone/out.c");
}

/* check_channels_catches makes sure the check above isn't blind: a small
 * file that breaks each rule is caught, and the allowed uses aren't. */
TEST(check_channels_catches)
{
	const char *src = "#include <stdio.h>\n"
	                  "#include <unistd.h>\n"
	                  "#define BAD fputs(\"x\", stderr)\n"
	                  "static FILE *g(void) { return stdout; }\n"
	                  "void to_stdout(const char *s) { fputs(s, stdout); }\n"
	                  "int refuse(int t) { fprintf(stderr, \"x\"); return t; }\n"
	                  "static void other(void)\n"
	                  "{\n"
	                  "\tprintf(\"x\");\n"
	                  "\tputs(\"x\");\n"
	                  "\tfprintf(stderr, \"x\");\n"
	                  "\twrite(STDOUT_FILENO, \"x\", 1);\n"
	                  "\twrite_all(2, \"x\", 1);\n"
	                  "\tperror(\"x\");\n"
	                  "\t/* stdout in a comment */ const char *s = \"stderr in a string\";\n"
	                  "\tstruct { int printf; } o; o.printf = 1; (void)s; (void)g;\n"
	                  "}\n";
	violations v = check_channels("src/cmd/qclone/out.c", src);
	if (v.n != 8)
		for (size_t i = 0; i < v.n; i++)
			t_logf("%d: %s", v.v[i].line, v.v[i].what);
	CHECK(v.n == 8, "the check found %zu violations, want 8 (the macro, g, printf, puts, stderr in other, "
	                "STDOUT_FILENO, write_all(2, perror)",
	      v.n);
	violations w = check_channels("src/plan/plan.c", src);
	CHECK(w.n == 10, "in another file the check found %zu, want 10 (the allowed uses count too)", w.n);
	violations q = check_channels("src/base/base.c",
	                              "void qc_fatal(const char *f) { fputs(f, stderr); }\nvoid x(void) { fputc('x', stderr); }\n");
	CHECK(q.n == 1, "in base.c the check found %zu, want 1 (x, not qc_fatal)", q.n);
}
