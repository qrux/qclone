package extent

import "testing"

// The clone check's lookups never ask the kernel to flush (5.10.8); copy mode's and the
// survey's still do.
func TestMapSyncFlag(t *testing.T) {
	if fiemapCallFlags(false) != 0 || fiemapCallFlags(true) != fiemapFlagSync {
		t.Fatalf("fm_flags: %#x without sync, %#x with", fiemapCallFlags(false), fiemapCallFlags(true))
	}
}
