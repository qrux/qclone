package sysmem

import "testing"

func TestDefault(t *testing.T) {
	free, avail, err := read()
	if err != nil {
		t.Skip(err)
	}
	if free <= 0 || avail < free {
		t.Fatalf("free %d, available %d", free, avail)
	}
	// One reading: free memory moves between two calls, so Default's own
	// reading can't be held against this one.
	if d := pick(free, avail); d <= 0 || d > free || d > avail/2 {
		t.Fatalf("default %d (free %d, available %d)", d, free, avail)
	}
	if Default() <= 0 {
		t.Fatal("Default() read nothing")
	}
}
