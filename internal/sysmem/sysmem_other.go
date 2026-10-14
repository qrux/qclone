//go:build !darwin && !linux

package sysmem

import "errors"

func read() (free, avail int64, err error) { return 0, 0, errors.New("not known here") }
