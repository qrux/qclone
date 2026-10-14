//go:build linux && (amd64 || arm64)

package copier

import (
	"os"
	"syscall"
)

// noCache is the nearest Linux has to macOS's F_NOCACHE without O_DIRECT
// (whose alignment rules a file's odd-sized tail breaks): no read-ahead
// (POSIX_FADV_RANDOM), so the reads in flight are the ones qclone made. The
// page cache still takes what's read and written; the batch flush (syncfs)
// is what puts writes on the disk.
func noCache(f *os.File) {
	const posixFadvRandom = 1
	syscall.Syscall6(syscall.SYS_FADVISE64, f.Fd(), 0, 0, posixFadvRandom, 0, 0)
}
