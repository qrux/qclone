package xattr

import (
	"bytes"
	"errors"
	"os"
	"path/filepath"
	"reflect"
	"strings"
	"testing"
)

func TestSetGetListRemoveCopy(t *testing.T) {
	dir := t.TempDir()
	a, b := filepath.Join(dir, "a"), filepath.Join(dir, "b")
	os.WriteFile(a, []byte("x"), 0o644)
	os.WriteFile(b, []byte("y"), 0o644)
	big := bytes.Repeat([]byte("0123456789"), 1000) // past Get's first buffer
	if err := Set(a, "user.qrux.test.big", big); err != nil {
		t.Fatal(err)
	}
	if err := Set(a, "user.qrux.test.small", []byte("hi")); err != nil {
		t.Fatal(err)
	}
	if v, err := Get(a, "user.qrux.test.big"); err != nil || !bytes.Equal(v, big) {
		t.Fatalf("big: %d bytes, %v", len(v), err)
	}
	if _, err := Get(a, "user.qrux.test.none"); !IsMissing(err) {
		t.Fatalf("missing: %v", err)
	}
	names, err := List(a)
	if err != nil {
		t.Fatal(err)
	}
	var ours []string
	for _, n := range names {
		if strings.HasPrefix(n, "user.qrux.test.") {
			ours = append(ours, n)
		}
	}
	if want := []string{"user.qrux.test.big", "user.qrux.test.small"}; !reflect.DeepEqual(ours, want) {
		t.Fatalf("list: %v", ours)
	}
	if err := Copy(a, b, func(n string) bool { return n != "user.qrux.test.small" }); err != nil {
		t.Fatal(err)
	}
	if v, _ := Get(b, "user.qrux.test.big"); !bytes.Equal(v, big) {
		t.Error("big not copied")
	}
	if _, err := Get(b, "user.qrux.test.small"); !IsMissing(err) {
		t.Error("small copied though left out")
	}
	if err := Remove(a, "user.qrux.test.small"); err != nil {
		t.Fatal(err)
	}
	if err := Remove(a, "user.qrux.test.small"); err != nil {
		t.Fatalf("removing twice: %v", err)
	}
	// Directories carry them too.
	if err := Set(dir, "user.qrux.test.dir", []byte("d")); err != nil {
		t.Fatal(err)
	}
}

// A symlink's own attributes, never its target's: on Linux through the l
// calls, on macOS through XATTR_NOFOLLOW (spec qclone-v7.3 7.4, 10.17).
func TestSymlinkNotFollowed(t *testing.T) {
	dir := t.TempDir()
	f := filepath.Join(dir, "target")
	os.WriteFile(f, []byte("x"), 0o644)
	if err := Set(f, "user.qrux.revfs.v", []byte("1")); err != nil {
		t.Skip("no extended attributes here:", err)
	}
	link := filepath.Join(dir, "link")
	if err := os.Symlink(f, link); err != nil {
		t.Fatal(err)
	}
	names, err := List(link)
	if err != nil && !errors.Is(err, ErrNotSupported) {
		t.Fatal(err)
	}
	for _, n := range names {
		if n == "user.qrux.revfs.v" {
			t.Fatal("listing the link listed its target's attributes")
		}
	}
	if _, err := Get(link, "user.qrux.revfs.v"); err == nil {
		t.Fatal("reading the link read its target's attribute")
	}
	Remove(link, "user.qrux.revfs.v")
	if v, err := Get(f, "user.qrux.revfs.v"); err != nil || string(v) != "1" {
		t.Fatal("removing from the link removed the target's attribute")
	}
}
