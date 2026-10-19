package ui

import (
	"fmt"
	"strings"
	"unicode/utf8"
)

// ShellQuote writes a path so it can be pasted into a POSIX shell (zsh, bash)
// as it stands and can't act on the terminal (spec qclone-v7.3 5.17.8). A
// path that's valid UTF-8 with no control byte (below 0x20, 0x7f, or a C1
// control, U+0080 to U+009F) goes in single quotes, each ' as '\''. Anything
// else goes in the $'...' form, with each control, and each byte that isn't
// part of valid UTF-8, as \xNN (a C1 control as its two UTF-8 bytes), and \
// and ' as \\ and \'. Every path the scan, the study, --remove-revfs-xattrs
// and the refusals print goes through it.
func ShellQuote(p string) string {
	if utf8.ValidString(p) && !hasControl(p) {
		return "'" + strings.ReplaceAll(p, "'", `'\''`) + "'"
	}
	var b strings.Builder
	b.WriteString("$'")
	for i := 0; i < len(p); {
		r, n := utf8.DecodeRuneInString(p[i:])
		switch {
		case r == utf8.RuneError && n <= 1:
			fmt.Fprintf(&b, `\x%02x`, p[i])
		case r < 0x20 || r == 0x7f || (r >= 0x80 && r <= 0x9f):
			for k := 0; k < n; k++ {
				fmt.Fprintf(&b, `\x%02x`, p[i+k])
			}
		case r == '\\':
			b.WriteString(`\\`)
		case r == '\'':
			b.WriteString(`\'`)
		default:
			b.WriteString(p[i : i+n])
		}
		i += n
	}
	b.WriteString("'")
	return b.String()
}

func hasControl(s string) bool {
	for _, r := range s {
		if r < 0x20 || r == 0x7f || (r >= 0x80 && r <= 0x9f) {
			return true
		}
	}
	return false
}
