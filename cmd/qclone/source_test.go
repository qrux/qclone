package main

// The output-channel source check (spec qclone-v7.3 10.4's last sentence,
// as amended by Q): in cmd/qclone and every package under internal/, test
// files aside, nothing writes stdout but toStdout (--help and --version),
// nothing writes stderr but refuse (refusal and bad-usage lines), and
// nothing calls fmt.Print, fmt.Printf or fmt.Println, which write stdout.
// cmd/mkdemo is a separate tool and isn't checked.

import (
	"go/ast"
	"go/parser"
	"go/token"
	"io/fs"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"testing"
)

// allowed is where each standard stream may be named: in cmd/qclone only,
// inside one function each.
var allowed = map[string]string{"Stdout": "toStdout", "Stderr": "refuse"}

func TestSourceOutputChannels(t *testing.T) {
	here, err := os.Getwd() // the test runs in cmd/qclone
	if err != nil {
		t.Fatal(err)
	}
	modRoot := filepath.Dir(filepath.Dir(here))
	if _, err := os.Stat(filepath.Join(modRoot, "go.mod")); err != nil {
		t.Fatalf("the module root isn't two folders up from %s: %v", here, err)
	}
	var files []string
	add := func(dir string) {
		ents, err := os.ReadDir(dir)
		if err != nil {
			t.Fatal(err)
		}
		for _, e := range ents {
			n := e.Name()
			if !e.IsDir() && strings.HasSuffix(n, ".go") && !strings.HasSuffix(n, "_test.go") {
				files = append(files, filepath.Join(dir, n))
			}
		}
	}
	add(here)
	filepath.WalkDir(filepath.Join(modRoot, "internal"), func(p string, d fs.DirEntry, err error) error {
		if err == nil && d.IsDir() && d.Name() != "testdata" {
			add(p)
		}
		return nil
	})
	if len(files) < 10 {
		t.Fatalf("found only %d source files; the walk went wrong", len(files))
	}
	fset := token.NewFileSet()
	for _, path := range files {
		f, err := parser.ParseFile(fset, path, nil, 0)
		if err != nil {
			t.Errorf("%s: %v", path, err)
			continue
		}
		rel, _ := filepath.Rel(modRoot, path)
		inMain := filepath.Dir(path) == here
		for _, v := range checkChannels(f, inMain) {
			t.Errorf("%s:%d: %s", rel, fset.Position(v.pos).Line, v.what)
		}
	}
}

type violation struct {
	pos  token.Pos
	what string
}

// checkChannels lists every place in f that names os.Stdout, os.Stderr
// (or syscall's), calls fmt.Print, Printf or Println, or calls the builtin
// print or println, outside the function allowed for it (in package main
// only).
func checkChannels(f *ast.File, inMain bool) []violation {
	// The names the file gives the packages that matter.
	names := map[string]string{} // local name -> import path
	for _, im := range f.Imports {
		p, _ := strconv.Unquote(im.Path.Value)
		local := p[strings.LastIndex(p, "/")+1:]
		if im.Name != nil {
			local = im.Name.Name
		}
		switch p {
		case "os", "fmt", "syscall", "golang.org/x/sys/unix":
			names[local] = p
		}
	}
	var out []violation
	check := func(fn string, node ast.Node) {
		ast.Inspect(node, func(n ast.Node) bool {
			switch n := n.(type) {
			case *ast.SelectorExpr:
				id, ok := n.X.(*ast.Ident)
				if !ok || id.Obj != nil {
					return true
				}
				pkg := names[id.Name]
				sel := n.Sel.Name
				switch {
				case (pkg == "os" || pkg == "syscall" || pkg == "golang.org/x/sys/unix") && (sel == "Stdout" || sel == "Stderr"):
					if !(pkg == "os" && inMain && fn == allowed[sel]) {
						where := "outside any function"
						if fn != "" {
							where = "in " + fn
						}
						out = append(out, violation{n.Pos(), id.Name + "." + sel + " " + where + " (only " + allowed[sel] + " in cmd/qclone may use os." + sel + ")"})
					}
				case pkg == "fmt" && (sel == "Print" || sel == "Printf" || sel == "Println"):
					out = append(out, violation{n.Pos(), "fmt." + sel + " writes stdout"})
				}
			case *ast.CallExpr:
				if id, ok := n.Fun.(*ast.Ident); ok && id.Obj == nil && (id.Name == "print" || id.Name == "println") {
					out = append(out, violation{n.Pos(), "the builtin " + id.Name + " writes stderr"})
				}
			}
			return true
		})
	}
	for _, d := range f.Decls {
		if fd, ok := d.(*ast.FuncDecl); ok {
			name := fd.Name.Name
			if fd.Recv != nil {
				name = "a method " + name // methods are never the allowed functions
			}
			check(name, fd)
			continue
		}
		check("", d)
	}
	return out
}

// TestCheckChannelsCatches makes sure the check above isn't blind: a small
// file that breaks each rule is caught, and the two allowed uses aren't.
func TestCheckChannelsCatches(t *testing.T) {
	src := `package main
import (
	"fmt"
	stdos "os"
)
var w = stdos.Stdout
func toStdout(s string) { stdos.Stdout.WriteString(s) }
func refuse() { fmt.Fprintln(stdos.Stderr, "x") }
func other() {
	fmt.Println("x")
	fmt.Printf("x")
	fmt.Print("x")
	fmt.Fprintln(stdos.Stderr, "x")
	println("x")
	f := fmt.Println
	_ = f
}
`
	f, err := parser.ParseFile(token.NewFileSet(), "x.go", src, 0)
	if err != nil {
		t.Fatal(err)
	}
	got := checkChannels(f, true)
	if len(got) != 7 {
		for _, v := range got {
			t.Log(v.what)
		}
		t.Fatalf("the check found %d violations, want 7 (the var, three fmt.Print calls, os.Stderr in other, println, fmt.Println as a value)", len(got))
	}
	if n := len(checkChannels(f, false)); n != 9 {
		t.Errorf("outside package main the check found %d, want 9 (the allowed uses count too)", n)
	}
}
