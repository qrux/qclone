//go:build linux

package extent

import (
	"encoding/binary"
	"os"
	"syscall"
	"unsafe"
)

const (
	fsIocFiemap      = 0xC020660B
	fiemapFlagSync   = 0x1
	fiemapExtentLast = 0x1
	headerSize       = 32
	extentSize       = 56
	perCall          = 256
)

// of uses FIEMAP, in calls of up to 256 extents, with FIEMAP_FLAG_SYNC when
// sync is set. Each extent keeps its flags.
func of(f *os.File, size int64, sync bool) ([]Extent, error) {
	callFlags := fiemapCallFlags(sync)
	var es []Extent
	buf := make([]byte, headerSize+perCall*extentSize)
	for start := uint64(0); start < uint64(size); {
		for i := range buf[:headerSize] {
			buf[i] = 0
		}
		binary.LittleEndian.PutUint64(buf[0:], start)
		binary.LittleEndian.PutUint64(buf[8:], uint64(size)-start)
		binary.LittleEndian.PutUint32(buf[16:], callFlags)
		binary.LittleEndian.PutUint32(buf[24:], perCall)
		if _, _, e := syscall.Syscall(syscall.SYS_IOCTL, f.Fd(), fsIocFiemap, uintptr(unsafe.Pointer(&buf[0]))); e != 0 {
			if e == syscall.ENOTSUP || e == syscall.EOPNOTSUPP || e == syscall.ENOTTY {
				return nil, ErrNoMap
			}
			return nil, e
		}
		n := int(binary.LittleEndian.Uint32(buf[20:]))
		if n == 0 {
			break // a hole to the end
		}
		last := false
		for i := 0; i < n; i++ {
			x := buf[headerSize+i*extentSize:]
			e := Extent{
				Logical:  int64(binary.LittleEndian.Uint64(x[0:])),
				Physical: int64(binary.LittleEndian.Uint64(x[8:])),
				Length:   int64(binary.LittleEndian.Uint64(x[16:])),
			}
			flags := binary.LittleEndian.Uint32(x[40:])
			e.Flags = flags &^ fiemapExtentLast
			if e.Logical+e.Length > size {
				e.Length = size - e.Logical
			}
			es = append(es, e)
			start = uint64(e.Logical + e.Length)
			last = flags&fiemapExtentLast != 0
		}
		if last {
			break
		}
	}
	return es, nil
}

// fiemapCallFlags is the request's fm_flags: FIEMAP_FLAG_SYNC only for sync.
func fiemapCallFlags(sync bool) uint32 {
	if sync {
		return fiemapFlagSync
	}
	return 0
}
