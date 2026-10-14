//go:build !darwin && !linux

package plan

// FSType: not known here.
func FSType(path string) string { return "" }
