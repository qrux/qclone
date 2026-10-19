/* exit.c: see exit.h. */
#include "exit/exit.h"

exit_refusal *exit_new(int code, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	char *reason = xvasprintf(fmt, ap);
	va_end(ap);
	char *line = xasprintf("qclone: %s (exit %d)", reason, code);
	exit_refusal *r = xcalloc(1, sizeof *r);
	r->code = code;
	vec_push(&r->lines, line);
	free(reason);
	return r;
}

exit_refusal *exit_block_v(int code, char *const *lines, size_t n)
{
	if (n == 0)
		qc_fatal("exit_block: no lines");
	exit_refusal *r = xcalloc(1, sizeof *r);
	r->code = code;
	for (size_t i = 0; i + 1 < n; i++)
		strvec_push(&r->lines, lines[i]);
	vec_push(&r->lines, xasprintf("%s (exit %d)", lines[n - 1], code));
	return r;
}

exit_refusal *exit_block(int code, const char *line, ...)
{
	VEC(char *) l = {0};
	va_list ap;
	va_start(ap, line);
	for (const char *s = line; s != NULL; s = va_arg(ap, const char *))
		vec_push(&l, (char *)s);
	va_end(ap);
	exit_refusal *r = exit_block_v(code, l.v, l.n);
	vec_free(&l);
	return r;
}

exit_refusal *exit_refusal_name(exit_refusal *r, const char *what, const char *quoted)
{
	vec_push(&r->paths, xasprintf("qclone: %s is %s", what, quoted));
	return r;
}

char *exit_refusal_error(const exit_refusal *r) { return strvec_join(&r->lines, "\n"); }

void exit_refusal_free(exit_refusal *r)
{
	if (r == NULL)
		return;
	strvec_free(&r->lines);
	strvec_free(&r->paths);
	free(r);
}
