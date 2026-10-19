//go:build linux

package xattr

import (
	"errors"
	"syscall"
	"unsafe"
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

// The l calls act on a symlink itself, never its target, as XATTR_NOFOLLOW
// does on macOS (spec qclone-v7.3 7.4). Go's syscall package doesn't wrap
// them, and qclone has no third-party modules, so they're raw system calls.

func ptr(b []byte) unsafe.Pointer {
	if len(b) == 0 {
		return nil
	}
	return unsafe.Pointer(&b[0])
}

func errno(e syscall.Errno) error {
	if e == 0 {
		return nil
	}
	return wrap(e)
}

func get(path, name string, buf []byte) (int, error) {
	p, err := syscall.BytePtrFromString(path)
	if err != nil {
		return 0, err
	}
	n, err := syscall.BytePtrFromString(name)
	if err != nil {
		return 0, err
	}
	r, _, e := syscall.Syscall6(syscall.SYS_LGETXATTR, uintptr(unsafe.Pointer(p)), uintptr(unsafe.Pointer(n)), uintptr(ptr(buf)), uintptr(len(buf)), 0, 0)
	return int(r), errno(e)
}

func list(path string, buf []byte) (int, error) {
	p, err := syscall.BytePtrFromString(path)
	if err != nil {
		return 0, err
	}
	r, _, e := syscall.Syscall(syscall.SYS_LLISTXATTR, uintptr(unsafe.Pointer(p)), uintptr(ptr(buf)), uintptr(len(buf)))
	return int(r), errno(e)
}

func set(path, name string, value []byte) error {
	p, err := syscall.BytePtrFromString(path)
	if err != nil {
		return err
	}
	n, err := syscall.BytePtrFromString(name)
	if err != nil {
		return err
	}
	_, _, e := syscall.Syscall6(syscall.SYS_LSETXATTR, uintptr(unsafe.Pointer(p)), uintptr(unsafe.Pointer(n)), uintptr(ptr(value)), uintptr(len(value)), 0, 0)
	return errno(e)
}

func remove(path, name string) error {
	p, err := syscall.BytePtrFromString(path)
	if err != nil {
		return err
	}
	n, err := syscall.BytePtrFromString(name)
	if err != nil {
		return err
	}
	_, _, e := syscall.Syscall(syscall.SYS_LREMOVEXATTR, uintptr(unsafe.Pointer(p)), uintptr(unsafe.Pointer(n)), 0)
	return errno(e)
}
