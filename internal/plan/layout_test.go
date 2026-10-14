package plan

import (
	"context"
	"os"
	"path/filepath"
	"reflect"
	"runtime"
	"testing"
)

func walkNames(t *testing.T, root string, s Sort) []string {
	t.Helper()
	p, err := Resolve([]string{root + "/", filepath.Join(t.TempDir(), "dst")})
	if err != nil {
		t.Fatal(err)
	}
	var got []string
	Walk(context.Background(), p, s, func(e Entry) bool {
		if e.Rel != "" && !e.Info.IsDir() {
			got = append(got, e.Rel)
		}
		return true
	})
	return got
}

// The spec's example (v6.2 5.9.4), and Finder's order for the same tree.
func TestLayouts(t *testing.T) {
	root := t.TempDir()
	for _, f := range []string{".hidden", "README", "Z.txt", "b/x", "b/y", "c.txt"} {
		os.MkdirAll(filepath.Join(root, filepath.Dir(f)), 0o755)
		os.WriteFile(filepath.Join(root, f), nil, 0o644)
	}
	if got, want := walkNames(t, root, SortBytes), []string{".hidden", "README", "Z.txt", "b/x", "b/y", "c.txt"}; !reflect.DeepEqual(got, want) {
		t.Errorf("unix: %q, want %q", got, want)
	}
	// Finder: the folder's own files first, case ignored, then b/.
	if got, want := walkNames(t, root, SortFinder), []string{".hidden", "c.txt", "README", "Z.txt", "b/x", "b/y"}; !reflect.DeepEqual(got, want) {
		t.Errorf("finder: %q, want %q", got, want)
	}
}

func TestFinderOrderNumbers(t *testing.T) {
	names := []string{"IMG_10.jpg", "img_2.jpg", "IMG_1.jpg", "IMG_100.jpg", "IMG_9.JPG"}
	var got []string
	for _, i := range FinderOrder(names) {
		got = append(got, names[i])
	}
	want := []string{"IMG_1.jpg", "img_2.jpg", "IMG_9.JPG", "IMG_10.jpg", "IMG_100.jpg"}
	if !reflect.DeepEqual(got, want) {
		t.Errorf("%q, want %q", got, want)
	}
	if !lessFinder("IMG_2", "img_10") || lessFinder("b", "A") || !lessFinder("a", "B") {
		t.Error("lessFinder")
	}
}

func TestDefaultLayout(t *testing.T) {
	for fs, want := range map[string]Layout{"apfs": LayoutFinder, "hfs": LayoutFinder, "ext4": LayoutUnix, "xfs": LayoutUnix, "btrfs": LayoutUnix, "exfat": LayoutUnix} {
		if got := DefaultLayout(fs); got != want {
			t.Errorf("%s: %v, want %v", fs, got, want)
		}
	}
	if runtime.GOOS == "darwin" {
		if fs := FSType(t.TempDir()); fs != "apfs" {
			t.Logf("temp folder is on %q", fs)
		}
	}
	for in, want := range map[string]Layout{"finder": LayoutFinder, "unix": LayoutUnix} {
		if l, err := ParseLayout(in); err != nil || l != want || l.String() != in {
			t.Errorf("ParseLayout(%q) = %v, %v", in, l, err)
		}
	}
	if _, err := ParseLayout("dfs"); err == nil {
		t.Error("ParseLayout took dfs")
	}
}
