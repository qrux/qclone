package tag

import (
	"os"
	"os/exec"
	"path/filepath"
	"reflect"
	"runtime"
	"strings"
	"testing"

	"qclone/internal/xattr"
)

func TestRoundTrip(t *testing.T) {
	for _, tags := range [][]string{
		nil,
		{"Yellow\n5"},
		{"Work", "Red\n6", "Ünïcødé tag", strings.Repeat("long", 10)},
		func() []string { // more than 255 objects: two-byte references
			var s []string
			for i := 0; i < 300; i++ {
				s = append(s, "t")
			}
			return s
		}(),
	} {
		got, err := decodeTags(encodeTags(tags))
		if err != nil {
			t.Fatal(err)
		}
		if len(got) != len(tags) || len(tags) > 0 && !reflect.DeepEqual(got, tags) {
			t.Errorf("%q came back %q", tags, got)
		}
	}
	if _, err := decodeTags([]byte("bplist00 garbage that is long enough to have a trailer......")); err == nil {
		t.Error("garbage decoded")
	}
}

// What macOS itself writes (plutil makes the binary plist) reads back.
func TestReadsWhatMacOSWrites(t *testing.T) {
	if runtime.GOOS != "darwin" {
		t.Skip("macOS only")
	}
	dir := t.TempDir()
	xml := filepath.Join(dir, "t.plist")
	os.WriteFile(xml, []byte(`<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><array><string>Green
2</string><string>Projekt Ö</string></array></plist>`), 0o644)
	if out, err := exec.Command("plutil", "-convert", "binary1", xml).CombinedOutput(); err != nil {
		t.Skipf("plutil: %v %s", err, out)
	}
	b, _ := os.ReadFile(xml)
	got, err := decodeTags(b)
	if err != nil || !reflect.DeepEqual(got, []string{"Green\n2", "Projekt Ö"}) {
		t.Fatalf("got %q, %v", got, err)
	}
	// And plutil reads what this writes.
	out := filepath.Join(dir, "ours.plist")
	os.WriteFile(out, encodeTags([]string{"Yellow\n5", "Projekt Ö"}), 0o644)
	if b, err := exec.Command("plutil", "-convert", "xml1", "-o", "-", out).Output(); err != nil || !strings.Contains(string(b), "Projekt Ö") || !strings.Contains(string(b), "Yellow") {
		t.Fatalf("plutil can't read ours: %v %s", err, b)
	}
}

func TestAddRemoveLeavesOthers(t *testing.T) {
	if !Enabled {
		t.Skip("no Finder tags here")
	}
	p := filepath.Join(t.TempDir(), "f")
	os.WriteFile(p, nil, 0o644)
	if err := Add(p); err != nil {
		t.Fatal(err)
	}
	if tags, _ := Read(p); !reflect.DeepEqual(tags, []string{"Yellow\n5"}) {
		t.Fatalf("after Add: %q", tags)
	}
	if err := Remove(p, false); err != nil {
		t.Fatal(err)
	}
	if _, err := xattr.Get(p, Attr); !xattr.IsMissing(err) {
		t.Fatalf("attribute left: %v", err)
	}
	xattr.Set(p, Attr, encodeTags([]string{"Work", "Red\n6"}))
	Add(p)
	if tags, _ := Read(p); !reflect.DeepEqual(tags, []string{"Work", "Red\n6", "Yellow\n5"}) {
		t.Fatalf("with others: %q", tags)
	}
	Remove(p, false)
	if tags, _ := Read(p); !reflect.DeepEqual(tags, []string{"Work", "Red\n6"}) {
		t.Fatalf("others not kept: %q", tags)
	}
	// An item whose source was yellow keeps it.
	xattr.Set(p, Attr, encodeTags([]string{"Yellow\n5"}))
	Add(p)
	Remove(p, true)
	if tags, _ := Read(p); !reflect.DeepEqual(tags, []string{"Yellow\n5"}) {
		t.Fatalf("own yellow lost: %q", tags)
	}
	// Unreadable tags are left alone.
	xattr.Set(p, Attr, []byte("not a plist"))
	Add(p)
	if b, _ := xattr.Get(p, Attr); string(b) != "not a plist" {
		t.Fatalf("damaged tags overwritten: %q", b)
	}
}
