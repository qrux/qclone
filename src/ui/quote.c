/* quote.c: paths written so they paste into a shell (ui_shell_quote). */
#include "ui/internal.h"

static bool is_control(int32_t r) { return r < 0x20 || r == 0x7f || (r >= 0x80 && r <= 0x9f); }

/* valid_plain reports whether s is valid UTF-8 with no control character:
 * Go's utf8.ValidString(s) && !hasControl(s). */
static bool valid_plain(const char *s)
{
	size_t n = strlen(s), size;
	for (size_t i = 0; i < n; i += size) {
		int32_t r = ui_utf8_decode(s + i, n - i, &size);
		if ((r == UI_RUNE_ERROR && size == 1) || is_control(r))
			return false;
	}
	return true;
}

char *ui_shell_quote(const char *p)
{
	sbuf b = {0};
	if (valid_plain(p)) {
		sb_addc(&b, '\'');
		for (const char *c = p; *c; c++) {
			if (*c == '\'')
				sb_add(&b, "'\\''");
			else
				sb_addc(&b, *c);
		}
		sb_addc(&b, '\'');
		return sb_take(&b);
	}
	sb_add(&b, "$'");
	size_t n = strlen(p), size;
	for (size_t i = 0; i < n; i += size) {
		int32_t r = ui_utf8_decode(p + i, n - i, &size);
		if (r == UI_RUNE_ERROR && size <= 1) {
			sb_printf(&b, "\\x%02x", (unsigned char)p[i]);
		} else if (is_control(r)) {
			for (size_t k = 0; k < size; k++)
				sb_printf(&b, "\\x%02x", (unsigned char)p[i + k]);
		} else if (r == '\\') {
			sb_add(&b, "\\\\");
		} else if (r == '\'') {
			sb_add(&b, "\\'");
		} else {
			sb_addn(&b, p + i, size);
		}
	}
	sb_addc(&b, '\'');
	return sb_take(&b);
}
