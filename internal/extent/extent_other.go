//go:build !darwin && !linux

package extent

import "os"

func of(f *os.File, size int64) ([]Extent, error) { return nil, ErrNoMap }
