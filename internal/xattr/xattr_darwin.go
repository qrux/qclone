//go:build darwin

package xattr

/*
#include <stdlib.h>
#include <errno.h>
#include <sys/xattr.h>

static ssize_t qx_get(const char *p, const char *n, void *b, size_t s, int *e) {
	ssize_t r = getxattr(p, n, b, s, 0, XATTR_NOFOLLOW);
	*e = r < 0 ? errno : 0;
	return r;
}
static ssize_t qx_list(const char *p, char *b, size_t s, int *e) {
	ssize_t r = listxattr(p, b, s, XATTR_NOFOLLOW);
	*e = r < 0 ? errno : 0;
	return r;
}
static int qx_set(const char *p, const char *n, const void *b, size_t s, int *e) {
	int r = setxattr(p, n, b, s, 0, XATTR_NOFOLLOW);
	*e = r < 0 ? errno : 0;
	return r;
}
static int qx_remove(const char *p, const char *n, int *e) {
	int r = removexattr(p, n, XATTR_NOFOLLOW);
	*e = r < 0 ? errno : 0;
	return r;
}
*/
import "C"

import (
	"errors"
	"syscall"
	"unsafe"
)

var errRange = syscall.ERANGE

const enoattr = syscall.Errno(93) // ENOATTR

// IsMissing: the attribute isn't set.
func IsMissing(err error) bool { return errors.Is(err, enoattr) }

func errnoErr(e C.int) error {
	switch err := syscall.Errno(e); err {
	case syscall.ENOTSUP:
		return ErrNotSupported
	default:
		return err
	}
}

func ptr(b []byte) unsafe.Pointer {
	if len(b) == 0 {
		return nil
	}
	return unsafe.Pointer(&b[0])
}

func get(path, name string, buf []byte) (int, error) {
	p, n := C.CString(path), C.CString(name)
	defer C.free(unsafe.Pointer(p))
	defer C.free(unsafe.Pointer(n))
	var e C.int
	r := C.qx_get(p, n, ptr(buf), C.size_t(len(buf)), &e)
	if r < 0 {
		return 0, errnoErr(e)
	}
	return int(r), nil
}

func list(path string, buf []byte) (int, error) {
	p := C.CString(path)
	defer C.free(unsafe.Pointer(p))
	var e C.int
	r := C.qx_list(p, (*C.char)(ptr(buf)), C.size_t(len(buf)), &e)
	if r < 0 {
		return 0, errnoErr(e)
	}
	return int(r), nil
}

func set(path, name string, value []byte) error {
	p, n := C.CString(path), C.CString(name)
	defer C.free(unsafe.Pointer(p))
	defer C.free(unsafe.Pointer(n))
	var e C.int
	if C.qx_set(p, n, ptr(value), C.size_t(len(value)), &e) < 0 {
		return errnoErr(e)
	}
	return nil
}

func remove(path, name string) error {
	p, n := C.CString(path), C.CString(name)
	defer C.free(unsafe.Pointer(p))
	defer C.free(unsafe.Pointer(n))
	var e C.int
	if C.qx_remove(p, n, &e) < 0 {
		return errnoErr(e)
	}
	return nil
}
