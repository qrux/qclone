package extent

import (
	"os"
	"path/filepath"
	"testing"
)

func TestMapsAFile(t *testing.T) {
	p := filepath.Join(t.TempDir(), "f")
	data := make([]byte, 3<<20+5)
	for i := range data {
		data[i] = byte(i * 7)
	}
	if err := os.WriteFile(p, data, 0o644); err != nil {
		t.Fatal(err)
	}
	f, _ := os.Open(p)
	f.Sync()
	f.Close()
	es, err := Path(p, int64(len(data)))
	if err == ErrNoMap {
		t.Skip("this file system doesn't map files")
	}
	if err != nil {
		t.Fatal(err)
	}
	var at int64
	for _, e := range es {
		if e.Logical != at || e.Length <= 0 || e.Physical < 0 {
			t.Fatalf("extents don't cover the file in order: %+v", es)
		}
		at += e.Length
	}
	if at != int64(len(data)) {
		t.Fatalf("extents cover %d of %d bytes", at, len(data))
	}
	if es, err := Path(p, 0); err != nil || len(es) != 0 {
		t.Fatalf("an empty map: %v %v", es, err)
	}
}

func TestMerge(t *testing.T) {
	got := Merge([]Extent{{0, 100, 10}, {10, 110, 5}, {15, 500, 5}, {20, 505, 0}, {20, 505, 1}})
	want := []Extent{{0, 100, 15}, {15, 500, 6}}
	if len(got) != len(want) || got[0] != want[0] || got[1] != want[1] {
		t.Fatalf("got %+v", got)
	}
}
