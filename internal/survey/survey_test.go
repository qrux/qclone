package survey

import (
	"context"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"qclone/internal/plan"
)

func TestSurvey(t *testing.T) {
	root := t.TempDir()
	for i, n := range []string{"a/zqalpha", "a/zqbeta", "b/zqgamma", "zqempty"} {
		os.MkdirAll(filepath.Join(root, filepath.Dir(n)), 0o755)
		os.WriteFile(filepath.Join(root, n), make([]byte, i*100000), 0o644)
	}
	r, err := Run(context.Background(), root, plan.LayoutFinder, nil)
	if err != nil {
		t.Fatal(err)
	}
	if r.Files != 4 || r.Empty != 1 || r.Dirs != 3 || r.Bytes != 600000 {
		t.Fatalf("%+v", r)
	}
	var mapped int64
	for _, b := range r.PerFile {
		mapped += b.Count
	}
	if mapped+r.Unmapped+r.Empty != r.Files {
		t.Fatalf("buckets %d + unmapped %d + empty %d != %d files", mapped, r.Unmapped, r.Empty, r.Files)
	}
	text := strings.Join(r.Lines(), "\n")
	for _, name := range []string{"zqalpha", "zqbeta", "zqgamma", "zqempty", root} {
		if strings.Contains(text, name) {
			t.Fatalf("the report names %q:\n%s", name, text)
		}
	}
	if !strings.Contains(text, "extents per file") {
		t.Fatalf("report:\n%s", text)
	}
}
