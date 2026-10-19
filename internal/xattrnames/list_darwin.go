//go:build darwin

package xattrnames

/*
#include <stdlib.h>
#include <errno.h>
#include <sys/xattr.h>

static ssize_t qn_list(const char *p, char *b, size_t s, int *e) {
	ssize_t r = listxattr(p, b, s, XATTR_NOFOLLOW);
	*e = r < 0 ? errno : 0;
	return r;
}
*/
import "C"

import (
	"syscall"
	"unsafe"
)

var errRange error = syscall.ERANGE

func list(path string, buf []byte) (int, error) {
	p := C.CString(path)
	defer C.free(unsafe.Pointer(p))
	var b *C.char
	if len(buf) > 0 {
		b = (*C.char)(unsafe.Pointer(&buf[0]))
	}
	var e C.int
	r := C.qn_list(p, b, C.size_t(len(buf)), &e)
	if r < 0 {
		if syscall.Errno(e) == syscall.ENOTSUP {
			return 0, ErrNotSupported
		}
		return 0, syscall.Errno(e)
	}
	return int(r), nil
}
