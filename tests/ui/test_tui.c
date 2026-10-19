/* test_tui.c: new in the C port (the Go package didn't test tui.go). The
 * TUI and --plain write into a pipe here, never to the terminal: what they
 * send, in what order, and when. */
#include "fixtures.h"

#include <fcntl.h>
#include <unistd.h>

/* drain reads whatever is in the pipe now. */
static char *drain(int fd)
{
	sbuf b = {0};
	sb_add(&b, "");
	char buf[4096];
	ssize_t n;
	while ((n = read(fd, buf, sizeof buf)) > 0)
		sb_addn(&b, buf, (size_t)n);
	return sb_take(&b);
}

static void mkpipe(int p[2])
{
	REQUIRE(pipe(p) == 0, "pipe: %s", strerror(errno));
	fcntl(p[0], F_SETFL, O_NONBLOCK);
}

TEST(terminal_size_of_a_pipe)
{
	int p[2];
	mkpipe(p);
	int w = -1, h = -1;
	ui_size(p[1], &w, &h);
	CHECK(w == 0 && h == 0, "a pipe's size is %dx%d, want 0x0", w, h);
	CHECK(!ui_is_terminal(p[1]), "a pipe is a terminal");
	close(p[0]);
	close(p[1]);
}

TEST(tui_draws_in_place)
{
	int p[2];
	mkpipe(p);
	status_snapshot s = fake_snapshot(mono_ns());
	ui_history *h = ui_history_new(s.start);
	char *src0 = xstrdup("/Volumes/Old/photos");
	const char *src[] = {src0};
	ui_frame f = mkframe(0, 0, false, src, 1, "/Users/q/rescue");
	ui_tui *t = ui_tui_new(p[1], &f, h);
	free(src0); /* the TUI keeps its own copy */
	src[0] = NULL;

	ui_tui_draw(t, &s);
	char *got = drain(p[0]);
	CHECK_STR(got, ""); /* nothing before start */
	free(got);

	ui_tui_start(t);
	got = drain(p[0]);
	CHECK_STR(got, "\x1b[?1049h\x1b[?25l\x1b[H\x1b[2J");
	free(got);

	ui_tui_draw(t, &s);
	got = drain(p[0]);
	CHECK(str_has_prefix(got, "\x1b[?2026h\x1b[H") && str_has_suffix(got, "\x1b[K\x1b[J\x1b[?2026l"),
	      "a frame isn't one synchronized update: \"%.40s\"...", got);
	/* a pipe has no size: 100x40 */
	ui_frame want_f = mkframe(100, 40, false, (const char *const[]){"/Volumes/Old/photos"}, 1, "/Users/q/rescue");
	ui_history *h2 = ui_history_new(s.start);
	strvec want = ui_render(&want_f, &s, h2);
	sbuf w = {0};
	sb_add(&w, "\x1b[?2026h\x1b[H");
	for (size_t i = 0; i < want.n; i++) {
		sb_add(&w, want.v[i]);
		sb_add(&w, "\x1b[K");
		if (i + 1 < want.n)
			sb_add(&w, "\r\n");
	}
	sb_add(&w, "\x1b[J\x1b[?2026l");
	CHECK(strcmp(got, sb_str(&w)) == 0, "the frame drawn isn't the 100x40 frame rendered");
	sb_free(&w);
	strvec_free(&want);
	free(got);

	ui_tui_restore(t);
	ui_tui_restore(t); /* safe twice: says it once */
	got = drain(p[0]);
	CHECK_STR(got, "\x1b[?25h\x1b[?1049l");
	free(got);
	ui_tui_draw(t, &s);
	got = drain(p[0]);
	CHECK_STR(got, ""); /* nothing after restore */
	free(got);

	s.done = true;
	ui_tui_stop(t, &s);
	got = drain(p[0]);
	CHECK(!contains(got, "\x1b[?1049l") && str_has_suffix(got, "\n") && !str_has_suffix(got, "\n\n"),
	      "the final frame: \"%s\"", got);
	CHECK(contains(got, "DONE in"), "the final frame doesn't say DONE:\n%s", got);
	int lines = 0;
	for (const char *c = got; *c; c++)
		lines += *c == '\n';
	CHECK(lines <= 40, "the final frame has %d lines", lines);
	/* a done frame has no footer: its blank last lines are dropped */
	char *strip = ui_strip_ansi(got);
	size_t n = strlen(strip);
	CHECK(n >= 2 && strip[n - 2] != ' ' && strip[n - 2] != '\n', "the final frame ends in a blank line");
	free(strip);
	free(got);

	ui_tui_free(t);
	ui_history_free(h2);
	ui_history_free(h);
	status_snapshot_free(&s);
	close(p[0]);
	close(p[1]);
}

TEST(plain_prints_every_so_often)
{
	int p[2];
	mkpipe(p);
	status_snapshot s = fake_snapshot(5 * NS_S); /* an instant near the clock's zero still prints first */
	ui_plain *pl = ui_plain_new(p[1], NS_S);
	ui_plain_maybe(pl, &s);
	char *got = drain(p[0]);
	char *line = ui_status_line(&s);
	char *want = xasprintf("%s\n", line);
	CHECK_STR(got, want);
	CHECK(!contains(got, "photos") && !contains(got, "Volumes"), "the status line has a path: %s", got);
	free(got);
	s.now += 999 * NS_MS;
	ui_plain_maybe(pl, &s);
	got = drain(p[0]);
	CHECK_STR(got, "");
	free(got);
	s.now += NS_MS;
	ui_plain_maybe(pl, &s);
	got = drain(p[0]);
	CHECK(contains(got, "qclone 0:01:36"), "a second later: \"%s\"", got);
	free(got);
	free(line);
	free(want);
	ui_plain_free(pl);
	status_snapshot_free(&s);
	close(p[0]);
	close(p[1]);
}
