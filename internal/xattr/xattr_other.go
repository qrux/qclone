//go:build !darwin && !linux

package xattr

import "errors"

var errRange = errors.New("unreachable")

// IsMissing: never, here.
func IsMissing(err error) bool { return false }

func get(path, name string, buf []byte) (int, error) { return 0, ErrNotSupported }
func list(path string, buf []byte) (int, error)      { return 0, ErrNotSupported }
func set(path, name string, value []byte) error      { return ErrNotSupported }
func remove(path, name string) error                 { return ErrNotSupported }
