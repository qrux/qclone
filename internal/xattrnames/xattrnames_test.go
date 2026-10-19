package xattrnames

import (
	"go/ast"
	"go/parser"
	"go/token"
	"os"
	"path/filepath"
	"reflect"
	"runtime"
	"strings"
	"testing"

	"qclone/internal/xattr"
)

func TestListsNamesNotFollowingLinks(t *testing.T) {
	dir := t.TempDir()
	f := filepath.Join(dir, "f")
	os.WriteFile(f, []byte("x"), 0o644)
	if err := xattr.Set(f, "user.qrux.test.b", []byte("1")); err != nil {
		t.Skip("no extended attributes here:", err)
	}
	xattr.Set(f, "user.qrux.test.a", []byte("2"))
	names, err := List(f)
	if err != nil {
		t.Fatal(err)
	}
	var ours []string
	for _, n := range names {
		if strings.HasPrefix(n, "user.qrux.test.") {
			ours = append(ours, n)
		}
	}
	if !reflect.DeepEqual(ours, []string{"user.qrux.test.a", "user.qrux.test.b"}) {
		t.Fatalf("names %q", names)
	}
	link := filepath.Join(dir, "link")
	os.Symlink(f, link)
	names, err = List(link)
	if err != nil {
		t.Fatal(err)
	}
	for _, n := range names {
		if strings.HasPrefix(n, "user.qrux.test.") {
			t.Fatalf("a symlink's names include its target's %s (%s)", n, runtime.GOOS)
		}
	}
}

// The package only lists: no get, set or remove, in Go or in its C.
func TestOnlyLists(t *testing.T) {
	files, _ := filepath.Glob("*.go")
	for _, p := range files {
		if strings.HasSuffix(p, "_test.go") {
			continue
		}
		src, _ := os.ReadFile(p)
		for _, bad := range []string{"getxattr", "setxattr", "removexattr", "SYS_LGETXATTR", "SYS_LSETXATTR", "SYS_LREMOVEXATTR", "SYS_GETXATTR", "SYS_SETXATTR", "SYS_REMOVEXATTR", "Getxattr", "Setxattr", "Removexattr", "qclone/internal/xattr\""} {
			if strings.Contains(string(src), bad) {
				t.Errorf("%s mentions %s", p, bad)
			}
		}
		f, err := parser.ParseFile(token.NewFileSet(), p, src, parser.ParseComments)
		if err != nil {
			t.Fatal(err)
		}
		for _, im := range f.Imports {
			switch im.Path.Value {
			case `"errors"`, `"sort"`, `"syscall"`, `"unsafe"`, `"C"`:
			default:
				t.Errorf("%s imports %s", p, im.Path.Value)
			}
		}
		ast.Inspect(f, func(n ast.Node) bool { return true })
	}
}
