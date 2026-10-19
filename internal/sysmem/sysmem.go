// Package sysmem reads how much memory is free, for the reorder buffer's
// default size (spec v6.2 5.4.1).
package sysmem

// Default is the reorder buffer's default: the smaller of free memory and
// half of available memory (macOS: available is free + inactive +
// speculative pages; Linux: MemFree and MemAvailable, an equivalent the spec
// leaves open), read once. 0 when it can't be read.
func Default() int64 {
	free, avail, err := read()
	if err != nil {
		return 0
	}
	return pick(free, avail)
}

func pick(free, avail int64) int64 { return min(free, avail/2) }

// HalfAvailable is the scan's default memory budget: half of available
// memory, read once; 0 when it can't be read. Free memory isn't counted
// against it: macOS keeps "free" small, and its inactive and speculative
// pages, which available counts, are given back as soon as they're asked
// for.
func HalfAvailable() int64 {
	_, avail, err := read()
	if err != nil {
		return 0
	}
	return avail / 2
}
