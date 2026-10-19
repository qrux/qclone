package scan

import (
	"go/ast"
	"go/parser"
	"go/token"
	"path/filepath"
	"strconv"
	"strings"
	"testing"
)

// parsePkg parses a folder's non-test Go files.
func parsePkg(t *testing.T, dir string) map[string]*ast.File {
	t.Helper()
	files, _ := filepath.Glob(filepath.Join(dir, "*.go"))
	out := map[string]*ast.File{}
	for _, p := range files {
		if strings.HasSuffix(p, "_test.go") {
			continue
		}
		f, err := parser.ParseFile(token.NewFileSet(), p, nil, parser.ParseComments)
		if err != nil {
			t.Fatal(err)
		}
		out[filepath.Base(p)] = f
	}
	return out
}

// The calls that write (10.4): to files, to metadata, to attributes.
var writingCalls = map[string]bool{
	"os.Create": true, "os.CreateTemp": true, "os.MkdirTemp": true, "os.Mkdir": true, "os.MkdirAll": true,
	"os.Remove": true, "os.RemoveAll": true, "os.Rename": true, "os.Chmod": true, "os.Chown": true,
	"os.Lchown": true, "os.Chtimes": true, "os.Truncate": true, "os.Link": true, "os.Symlink": true,
	"os.WriteFile": true, "extent.Path": true,
	"syscall.Setxattr": true, "syscall.Removexattr": true, "syscall.Chmod": true, "syscall.Fchmod": true,
	"syscall.Chown": true, "syscall.Fchown": true, "syscall.Lchown": true, "syscall.Utimes": true,
	"syscall.UtimesNano": true, "syscall.Futimes": true, "syscall.Chflags": true, "syscall.Fchflags": true,
	"syscall.Unlink": true, "syscall.Unlinkat": true, "syscall.Rmdir": true, "syscall.Rename": true,
	"syscall.Mkdir": true, "syscall.Link": true, "syscall.Symlink": true, "syscall.Truncate": true,
	"syscall.Ftruncate": true,
}

// readOnlyFlags are the only os.OpenFile flag names allowed outside
// createOutput and the terminal's opener.
var readOnlyFlags = map[string]bool{"os.O_RDONLY": true, "syscall.O_NOFOLLOW": true, "syscall.O_NONBLOCK": true,
	"syscall.O_CLOEXEC": true, "syscall.O_DIRECTORY": true, "readFlags": true, "dirFlags": true, "flags": true}

func selName(e ast.Expr) string {
	if s, ok := e.(*ast.SelectorExpr); ok {
		if x, ok := s.X.(*ast.Ident); ok {
			return x.Name + "." + s.Sel.Name
		}
	}
	if id, ok := e.(*ast.Ident); ok {
		return id.Name
	}
	return ""
}

// flagNames lists the identifiers in an OpenFile flags expression.
func flagNames(e ast.Expr) []string {
	var out []string
	ast.Inspect(e, func(n ast.Node) bool {
		switch x := n.(type) {
		case *ast.SelectorExpr:
			out = append(out, selName(x))
			return false
		case *ast.Ident:
			out = append(out, x.Name)
		}
		return true
	})
	return out
}

// checkSource fails on any write in a package's non-test files: a banned
// import, a writing call, an OpenFile with a flag that isn't read-only
// (outside the functions allowed to create outputs), a removal, or a write
// to stdout.
func checkSource(t *testing.T, dir string, bannedImports []string, allowOpen map[string]bool) {
	t.Helper()
	for name, f := range parsePkg(t, dir) {
		for _, im := range f.Imports {
			p, _ := strconv.Unquote(im.Path.Value)
			for _, b := range bannedImports {
				if p == b {
					t.Errorf("%s/%s imports %s", filepath.Base(dir), name, p)
				}
			}
		}
		for _, d := range f.Decls {
			fn, ok := d.(*ast.FuncDecl)
			if !ok || fn.Body == nil {
				continue
			}
			ast.Inspect(fn.Body, func(n ast.Node) bool {
				switch x := n.(type) {
				case *ast.SelectorExpr:
					if s := selName(x); s == "os.Stdout" {
						t.Errorf("%s: %s writes to stdout", name, fn.Name.Name)
					}
				case *ast.CallExpr:
					s := selName(x.Fun)
					if writingCalls[s] {
						t.Errorf("%s: %s calls %s", name, fn.Name.Name, s)
					}
					if strings.HasPrefix(s, "fmt.Print") {
						t.Errorf("%s: %s calls %s", name, fn.Name.Name, s)
					}
					if s == "os.OpenFile" && !allowOpen[fn.Name.Name] && len(x.Args) >= 2 {
						for _, fl := range flagNames(x.Args[1]) {
							if !readOnlyFlags[fl] && fl != "os" && fl != "syscall" {
								t.Errorf("%s: %s opens with %s", name, fn.Name.Name, fl)
							}
						}
					}
				}
				return true
			})
		}
	}
}

// The scan's source (10.4): no copier, tag, xattr or cleanup; no writing
// call; no open for writing but createOutput's; no removal; nothing to
// stdout. internal/dispatch writes nothing at all.
func TestSourceReadOnly(t *testing.T) {
	checkSource(t, ".", []string{"qclone/internal/copier", "qclone/internal/tag", "qclone/internal/xattr", "qclone/internal/cleanup", "golang.org/x/sys/unix"},
		map[string]bool{"createOutput": true})
	checkSource(t, "../dispatch", []string{"qclone/internal/xattr", "qclone/internal/tag", "qclone/internal/copier"}, nil)
	// The scan names only listxattr: no get, set or remove of an attribute.
	for name, f := range parsePkg(t, ".") {
		ast.Inspect(f, func(n ast.Node) bool {
			if c, ok := n.(*ast.CallExpr); ok {
				s := selName(c.Fun)
				for _, bad := range []string{"xattr", "Getxattr", "Setxattr", "Removexattr", "Listxattr"} {
					if strings.Contains(s, bad) && s != "xattrnames.List" {
						t.Errorf("%s calls %s", name, s)
					}
				}
			}
			return true
		})
	}
	// createOutput opens exclusively, never through a link.
	found := false
	for _, f := range parsePkg(t, ".") {
		for _, d := range f.Decls {
			if fn, ok := d.(*ast.FuncDecl); ok && fn.Name.Name == "createOutput" {
				ast.Inspect(fn, func(n ast.Node) bool {
					if c, ok := n.(*ast.CallExpr); ok && selName(c.Fun) == "os.OpenFile" {
						fl := strings.Join(flagNames(c.Args[1]), " ")
						for _, need := range []string{"os.O_CREATE", "os.O_EXCL", "syscall.O_NOFOLLOW"} {
							if !strings.Contains(fl, need) {
								t.Errorf("createOutput's open lacks %s", need)
							}
						}
						found = true
					}
					return true
				})
			}
		}
	}
	if !found {
		t.Error("createOutput doesn't open anything")
	}
}
