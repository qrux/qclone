//go:build linux

package xattr

import (
	"errors"
	"syscall"
)

var errRange = syscall.ERANGE

// IsMissing: the attribute isn't set (ENODATA on Linux).
func IsMissing(err error) bool { return errors.Is(err, syscall.ENODATA) }

func wrap(err error) error {
	if errors.Is(err, syscall.ENOTSUP) {
		return ErrNotSupported
	}
	return err
}

// The plain calls follow a symlink, but qclone only uses them on regular
// files and directories, which it has just checked with Lstat.
func get(path, name string, buf []byte) (int, error) {
	n, err := syscall.Getxattr(path, name, buf)
	return n, wrap(err)
}

func list(path string, buf []byte) (int, error) {
	n, err := syscall.Listxattr(path, buf)
	return n, wrap(err)
}

func set(path, name string, value []byte) error {
	return wrap(syscall.Setxattr(path, name, value, 0))
}

func remove(path, name string) error { return wrap(syscall.Removexattr(path, name)) }
