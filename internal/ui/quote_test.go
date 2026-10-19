package ui

import (
	"os/exec"
	"testing"
)

func TestShellQuote(t *testing.T) {
	for _, c := range []struct{ in, want string }{
		{"/Volumes/Photos", `'/Volumes/Photos'`},
		{"/Users/q/it's", `'/Users/q/it'\''s'`},
		{"/a b/c", `'/a b/c'`},
		{"/café", "'/café'"},
		{"/x\x1b[31m", `$'/x\x1b[31m'`},
		{"/a\nb", `$'/a\x0ab'`},
		{"/bad\xfe", `$'/bad\xfe'`},
		{"/c1\u0085", `$'/c1\xc2\x85'`},
		{"/it's\t", `$'/it\'s\x09'`},
		{`/back\slash` + "\x7f", `$'/back\\slash\x7f'`},
	} {
		if got := ShellQuote(c.in); got != c.want {
			t.Errorf("ShellQuote(%q) = %s, want %s", c.in, got, c.want)
		}
	}
}

// TestShellQuotePastes checks that zsh and bash read each quoted form back
// as the original bytes.
func TestShellQuotePastes(t *testing.T) {
	for _, sh := range []string{"bash", "zsh"} {
		path, err := exec.LookPath(sh)
		if err != nil {
			t.Logf("%s not found; skipped", sh)
			continue
		}
		for _, in := range []string{"/a b", "/it's", "/x\x1b[0m", "/a\nb", "/bad\xfe\xff", "/c1\u0085", `/b\s'`, "/café"} {
			out, err := exec.Command(path, "-c", "printf %s "+ShellQuote(in)).Output()
			if err != nil {
				t.Fatalf("%s: %v", sh, err)
			}
			if string(out) != in {
				t.Errorf("%s read %q back as %q", sh, in, out)
			}
		}
	}
}
