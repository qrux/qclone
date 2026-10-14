//go:build linux

package copier

import (
	"os"
	"syscall"
)

func preallocate(f *os.File, n int64) error {
	if n <= 0 {
		return nil
	}
	fi, err := f.Stat()
	if err != nil {
		return err
	}
	// FALLOC_FL_KEEP_SIZE (1): reserve without changing the size.
	return syscall.Fallocate(int(f.Fd()), 1, fi.Size(), n)
}

// fullSync flushes the whole file system f is on (syncfs), which on Linux
// also flushes the drive's cache.
func fullSync(f *os.File) error {
	if sysSyncfs == 0 {
		return f.Sync()
	}
	if _, _, e := syscall.Syscall(sysSyncfs, f.Fd(), 0, 0); e != 0 {
		return f.Sync()
	}
	return nil
}
