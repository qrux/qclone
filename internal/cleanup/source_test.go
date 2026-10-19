package cleanup_test

import (
	"fmt"
	"go/ast"
	"go/parser"
	"go/token"
	"os"
	"path"
	"path/filepath"
	"strconv"
	"strings"
	"testing"
)

// The source check (spec qclone-v7.3 7.18, 10.17, shaped like 10.4's): the
// package's only writing calls are xattr.Remove and the error file's one
// os.OpenFile in createErrorFile. Everything else that could write, start a
// helper, or print on stdout or stderr fails the test.
func TestSourceWritesOnlyRemovals(t *testing.T) {
	files, err := filepath.Glob("*.go")
	if err != nil {
		t.Fatal(err)
	}
	fset := token.NewFileSet()
	checked := 0
	sawOpener := false
	for _, name := range files {
		if strings.HasSuffix(name, "_test.go") {
			continue
		}
		src, err := os.ReadFile(name)
		if err != nil {
			t.Fatal(err)
		}
		problems, opener := checkSource(fset, name, src)
		for _, p := range problems {
			t.Error(p)
		}
		sawOpener = sawOpener || opener
		checked++
	}
	if checked == 0 {
		t.Fatal("no source files to check")
	}
	if !sawOpener {
		t.Error("no os.OpenFile in createErrorFile: where is the error file made?")
	}
}

// The check's own test: a source with every kind of forbidden call is caught
// line by line, and the allowed ones aren't.
func TestSourceCheckCatches(t *testing.T) {
	const src = `package x

import (
	"fmt"
	"io/ioutil"
	"os"
	"os/exec"
	"syscall"

	"qclone/internal/xattr"
)

func bad(p string, f *os.File) {
	xattr.Set(p, "user.x", nil) // BAD
	xattr.Get(p, "user.x") // BAD
	xattr.Copy(p, p, nil) // BAD
	os.Remove(p) // BAD
	os.RemoveAll(p) // BAD
	os.Rename(p, p) // BAD
	os.Chmod(p, 0) // BAD
	os.Chtimes(p, t0, t0) // BAD
	os.Chown(p, 0, 0) // BAD
	os.Lchown(p, 0, 0) // BAD
	os.Truncate(p, 0) // BAD
	os.Link(p, p) // BAD
	os.Symlink(p, p) // BAD
	os.WriteFile(p, nil, 0) // BAD
	os.Create(p) // BAD
	os.CreateTemp(p, "") // BAD
	os.Mkdir(p, 0) // BAD
	os.MkdirAll(p, 0) // BAD
	os.MkdirTemp(p, "") // BAD
	os.OpenFile(p, os.O_WRONLY, 0) // BAD
	os.OpenFile(p, os.O_RDONLY|os.O_APPEND, 0) // BAD
	os.OpenFile(p, flags, 0) // BAD
	syscall.Chflags(p, 0) // BAD
	syscall.Chmod(p, 0) // BAD
	syscall.Unlink(p) // BAD
	syscall.UtimesNano(p, nil) // BAD
	syscall.Syscall(0, 0, 0, 0) // BAD
	f.Chmod(0) // BAD
	f.Truncate(0) // BAD
	exec.Command("smartctl") // BAD
	fmt.Println("x") // BAD
	fmt.Fprintln(os.Stderr, "x") // BAD
}

func createErrorFile(p string) {
	os.OpenFile(p, os.O_WRONLY|os.O_CREATE|os.O_EXCL|syscall.O_NOFOLLOW, 0o600)
}

func good(p string) {
	os.OpenFile(p, os.O_RDONLY|syscall.O_NOFOLLOW|syscall.O_CLOEXEC, 0)
	xattr.List(p)
	xattr.Remove(p, "user.qrux.revfs.v")
	os.Lstat(p)
	os.Getwd()
	fmt.Sprintf("%s", p)
}
`
	fset := token.NewFileSet()
	problems, opener := checkSource(fset, "x.go", []byte(src))
	if !opener {
		t.Error("the check didn't see createErrorFile's opener")
	}
	caught := map[int]bool{}
	for _, p := range problems {
		// "x.go:LINE:COL: ..."
		parts := strings.SplitN(p, ":", 3)
		n, _ := strconv.Atoi(parts[1])
		caught[n] = true
	}
	for i, l := range strings.Split(src, "\n") {
		n := i + 1
		bad := strings.Contains(l, "// BAD") || strings.Contains(l, `"os/exec"`) || strings.Contains(l, `"io/ioutil"`)
		if bad && !caught[n] {
			t.Errorf("line %d not caught: %s", n, strings.TrimSpace(l))
		}
		if !bad && caught[n] {
			t.Errorf("line %d caught but allowed: %s", n, strings.TrimSpace(l))
		}
	}
	if t.Failed() {
		t.Logf("problems:\n%s", strings.Join(problems, "\n"))
	}
}

// What may be called, by package. A name not listed under a package that
// has a list is refused, so a new call is looked at before it's allowed.
var (
	// The os calls that write or make something.
	osWriters = set("Create", "CreateTemp", "MkdirTemp", "Mkdir", "MkdirAll", "Remove", "RemoveAll", "Rename",
		"Chmod", "Chown", "Lchown", "Chtimes", "Truncate", "Link", "Symlink", "WriteFile", "StartProcess", "NewFile")
	// internal/xattr: names listed and records removed; a value is never
	// read (7.4), and nothing is set.
	xattrAllowed = set("List", "Remove", "IsMissing")
	// internal/plan: the walk and the inside check.
	planAllowed = set("WalkFS", "Under", "SortBytes")
	// The flags a read-only open may carry.
	readOnlyFlags = set("O_RDONLY", "O_NOFOLLOW", "O_CLOEXEC", "O_DIRECTORY", "O_NONBLOCK")
	writeFlags    = set("O_WRONLY", "O_RDWR", "O_CREATE", "O_TRUNC", "O_APPEND", "O_EXCL")
	// syscall or x/sys/unix calls that write metadata, data or names, or
	// start a process, by prefix.
	sysWriters = []string{"Chflags", "Fchflags", "Chmod", "Fchmod", "Chown", "Fchown", "Lchown", "Utime", "Futime",
		"Unlink", "Rmdir", "Rename", "Link", "Symlink", "Mkdir", "Mkfifo", "Mknod", "Truncate", "Ftruncate",
		"Setxattr", "Lsetxattr", "Fsetxattr", "Removexattr", "Lremovexattr", "Fremovexattr", "Setattrlist",
		"Exchangedata", "Clonefile", "Open", "Creat", "Write", "Pwrite", "Syscall", "RawSyscall", "Exec", "ForkExec",
		"StartProcess", "Dup"}
	// Methods that write, whatever they're called on (an *os.File's, or the
	// seam's OpenFile, which would read file data: 7.5).
	writingMethods = set("Chmod", "Chown", "Chtimes", "Truncate", "WriteAt", "OpenFile", "Remove", "RemoveAll",
		"Rename", "Symlink", "Link", "Mkdir", "MkdirAll", "Chflags")
	// Imports that have no place here.
	badImports = map[string]string{
		"os/exec":                "starts a helper (10.8)",
		"io/ioutil":              "has WriteFile and TempFile",
		"C":                      "cgo could hide a write",
		"unsafe":                 "could hide a write",
		"qclone/internal/copier": "is copy mode's",
		"qclone/internal/tag":    "writes Finder tags",
	}
)

func set(names ...string) map[string]bool {
	m := map[string]bool{}
	for _, n := range names {
		m[n] = true
	}
	return m
}

// checkSource returns every forbidden call in one file, as "file:line:col:
// why", and whether it saw createErrorFile's os.OpenFile.
func checkSource(fset *token.FileSet, name string, src []byte) (problems []string, opener bool) {
	file, err := parser.ParseFile(fset, name, src, 0)
	if err != nil {
		return []string{err.Error()}, false
	}
	bad := func(pos token.Pos, format string, a ...interface{}) {
		problems = append(problems, fmt.Sprintf("%s: %s", fset.Position(pos), fmt.Sprintf(format, a...)))
	}
	imports := map[string]string{} // the name a file uses for a package, to its path
	for _, im := range file.Imports {
		p, _ := strconv.Unquote(im.Path.Value)
		if why, ok := badImports[p]; ok {
			bad(im.Pos(), "imports %s, which %s", p, why)
		}
		local := path.Base(p)
		if im.Name != nil {
			local = im.Name.Name
		}
		if local == "." || local == "_" {
			bad(im.Pos(), "imports %s as %s, which this check can't follow", p, local)
			continue
		}
		imports[local] = p
	}
	// pkgOf is the package a selector's left side names, if it names one
	// (not a variable declared in the file).
	pkgOf := func(x ast.Expr) string {
		id, ok := x.(*ast.Ident)
		if !ok || id.Obj != nil {
			return ""
		}
		return imports[id.Name]
	}
	for _, d := range file.Decls {
		fn := ""
		if fd, ok := d.(*ast.FuncDecl); ok {
			fn = fd.Name.Name
		}
		ast.Inspect(d, func(n ast.Node) bool {
			switch x := n.(type) {
			case *ast.SelectorExpr:
				if pkgOf(x.X) == "os" && (x.Sel.Name == "Stdout" || x.Sel.Name == "Stderr") {
					bad(x.Pos(), "uses os.%s: this mode shows things on the terminal only (7.8)", x.Sel.Name)
				}
			case *ast.CallExpr:
				sel, ok := x.Fun.(*ast.SelectorExpr)
				if !ok {
					return true
				}
				call := sel.Sel.Name
				switch pkg := pkgOf(sel.X); pkg {
				case "":
					if writingMethods[call] {
						bad(x.Pos(), "calls a .%s method, which writes or opens a file", call)
					}
				case "os":
					switch {
					case osWriters[call]:
						bad(x.Pos(), "calls os.%s, which writes", call)
					case call == "OpenFile" && fn == "createErrorFile":
						opener = true
						flags := flagNames(x.Args[1], pkgOf)
						for _, need := range []string{"O_CREATE", "O_EXCL", "O_NOFOLLOW"} {
							if !flags[need] {
								bad(x.Pos(), "the error file's open lacks %s: it must be exclusive and never through a symlink", need)
							}
						}
					case call == "OpenFile":
						if len(x.Args) < 2 || !readOnly(x.Args[1], pkgOf) {
							bad(x.Pos(), "calls os.OpenFile with flags that aren't a read-only constant, outside createErrorFile")
						}
					}
				case "syscall", "golang.org/x/sys/unix":
					for _, w := range sysWriters {
						if strings.HasPrefix(call, w) {
							bad(x.Pos(), "calls %s.%s, which writes or starts something", path.Base(pkg), call)
							break
						}
					}
				case "qclone/internal/xattr":
					if !xattrAllowed[call] {
						bad(x.Pos(), "calls xattr.%s: only List and Remove are allowed (7.4: no value is read, nothing is set)", call)
					}
				case "qclone/internal/plan":
					if !planAllowed[call] {
						bad(x.Pos(), "calls plan.%s, not known to be read-only: look at it and add it to the list", call)
					}
				case "os/exec":
					bad(x.Pos(), "calls exec.%s: this mode starts no helper (10.8)", call)
				case "fmt":
					if call == "Print" || call == "Printf" || call == "Println" {
						bad(x.Pos(), "calls fmt.%s, which writes on stdout", call)
					}
				}
			}
			return true
		})
	}
	return problems, opener
}

// flagNames is the constants an open's flags are built from.
func flagNames(e ast.Expr, pkgOf func(ast.Expr) string) map[string]bool {
	out := map[string]bool{}
	ast.Inspect(e, func(n ast.Node) bool {
		if s, ok := n.(*ast.SelectorExpr); ok {
			if p := pkgOf(s.X); p == "os" || p == "syscall" || p == "golang.org/x/sys/unix" {
				out[s.Sel.Name] = true
			}
		}
		return true
	})
	return out
}

// readOnly: e is only os/syscall read-only flag constants joined by |.
func readOnly(e ast.Expr, pkgOf func(ast.Expr) string) bool {
	switch x := e.(type) {
	case *ast.ParenExpr:
		return readOnly(x.X, pkgOf)
	case *ast.BinaryExpr:
		return x.Op == token.OR && readOnly(x.X, pkgOf) && readOnly(x.Y, pkgOf)
	case *ast.SelectorExpr:
		p := pkgOf(x.X)
		return (p == "os" || p == "syscall" || p == "golang.org/x/sys/unix") && readOnlyFlags[x.Sel.Name] && !writeFlags[x.Sel.Name]
	}
	return false
}
