//go:build linux

package xattrnames

import (
	"syscall"
	"unsafe"
)

var errRange error = syscall.ERANGE

// list is llistxattr(2), by raw system call (Go's syscall package doesn't
// wrap it): the names on a symlink itself, never its target.
func list(path string, buf []byte) (int, error) {
	p, err := syscall.BytePtrFromString(path)
	if err != nil {
		return 0, err
	}
	var b unsafe.Pointer
	if len(buf) > 0 {
		b = unsafe.Pointer(&buf[0])
	}
	r, _, e := syscall.Syscall(syscall.SYS_LLISTXATTR, uintptr(unsafe.Pointer(p)), uintptr(b), uintptr(len(buf)))
	switch e {
	case 0:
		return int(r), nil
	case syscall.ENOTSUP:
		return 0, ErrNotSupported
	}
	return 0, e
}
