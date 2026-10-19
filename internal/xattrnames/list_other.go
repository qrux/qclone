//go:build !darwin && !linux

package xattrnames

import "errors"

var errRange = errors.New("unused")

func list(path string, buf []byte) (int, error) { return 0, ErrNotSupported }
