//go:build darwin

package extent

/*
#include <fcntl.h>
#include <errno.h>
#include <sys/types.h>

// qe_map asks where the byte at off (and up to len after it) is.
static int qe_map(int fd, off_t off, off_t len, off_t *dev, off_t *contig) {
	struct log2phys l = {0};
	l.l2p_contigbytes = len;
	l.l2p_devoffset = off;
	if (fcntl(fd, F_LOG2PHYS_EXT, &l) < 0) return errno;
	*dev = l.l2p_devoffset;
	*contig = l.l2p_contigbytes;
	return 0;
}
*/
import "C"

import (
	"os"
	"syscall"
)

func of(f *os.File, size int64, _ bool) ([]Extent, error) {
	var es []Extent
	fd := C.int(f.Fd())
	for off := int64(0); off < size; {
		var dev, contig C.off_t
		if e := C.qe_map(fd, C.off_t(off), C.off_t(size-off), &dev, &contig); e != 0 {
			if syscall.Errno(e) == syscall.ENOTSUP || syscall.Errno(e) == syscall.EINVAL {
				return nil, ErrNoMap
			}
			return nil, syscall.Errno(e)
		}
		n := int64(contig)
		if n <= 0 {
			return nil, ErrNoMap // no progress: a hole, or a compressed file
		}
		n = min(n, size-off)
		es = append(es, Extent{Logical: off, Physical: int64(dev), Length: n})
		off += n
	}
	return es, nil
}
