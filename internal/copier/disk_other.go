//go:build !darwin && !linux

package copier

import "os"

func preallocate(f *os.File, n int64) error { return nil }
func fullSync(f *os.File) error             { return f.Sync() }
