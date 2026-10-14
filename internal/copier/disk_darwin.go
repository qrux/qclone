//go:build darwin

package copier

/*
#include <fcntl.h>
#include <errno.h>
#include <unistd.h>

// qd_prealloc reserves len bytes for fd past its end, in one contiguous run
// if the file system can, else wherever.
static int qd_prealloc(int fd, off_t len) {
	fstore_t s = {F_ALLOCATECONTIG | F_ALLOCATEALL, F_PEOFPOSMODE, 0, len, 0};
	if (fcntl(fd, F_PREALLOCATE, &s) == 0) return 0;
	s.fst_flags = F_ALLOCATEALL;
	if (fcntl(fd, F_PREALLOCATE, &s) == 0) return 0;
	return errno;
}

// qd_fullsync flushes fd and asks the drive to flush its own cache.
static int qd_fullsync(int fd) {
	if (fcntl(fd, F_FULLFSYNC) == 0) return 0;
	if (fsync(fd) == 0) return 0;
	return errno;
}
*/
import "C"

import (
	"os"
	"syscall"
)

// preallocate reserves room for n more bytes of f, contiguous where the file
// system can, so a big file isn't split into extents (APFS ignores it).
func preallocate(f *os.File, n int64) error {
	if n <= 0 {
		return nil
	}
	if e := C.qd_prealloc(C.int(f.Fd()), C.off_t(n)); e != 0 {
		return syscall.Errno(e)
	}
	return nil
}

// fullSync is one real flush of everything written to f's file system:
// F_FULLFSYNC, which also empties the drive's own write cache.
func fullSync(f *os.File) error {
	if e := C.qd_fullsync(C.int(f.Fd())); e != 0 {
		return syscall.Errno(e)
	}
	return nil
}
