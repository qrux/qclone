// Package extent maps a file's bytes to where they sit on the disk: each
// extent is a contiguous run of the file at a known device offset (macOS:
// F_LOG2PHYS_EXT; Linux: the FIEMAP ioctl). qclone uses it to read a spinning
// disk in head order, and --survey (and qfrag) to measure fragmentation. It
// reads metadata only, never the file's data.
package extent

import (
	"errors"
	"os"
	"sort"
)

// Extent is one contiguous run of a file.
type Extent struct {
	Logical  int64 // offset in the file
	Physical int64 // offset on the device, in bytes
	Length   int64
}

// End is the device offset just past the extent.
func (e Extent) End() int64 { return e.Physical + e.Length }

// ErrNoMap: the file system doesn't say where a file's bytes are.
var ErrNoMap = errors.New("the file system doesn't map files to the disk")

// Of returns f's extents in file order, adjacent ones merged. size is how
// much of the file to map (its size). A file with no bytes has none.
func Of(f *os.File, size int64) ([]Extent, error) {
	if size <= 0 {
		return nil, nil
	}
	es, err := of(f, size)
	if err != nil {
		return nil, err
	}
	sort.Slice(es, func(i, j int) bool { return es[i].Logical < es[j].Logical })
	return Merge(es), nil
}

// Merge joins extents that continue each other in the file and on the disk.
func Merge(es []Extent) []Extent {
	var out []Extent
	for _, e := range es {
		if e.Length <= 0 {
			continue
		}
		if n := len(out); n > 0 {
			p := &out[n-1]
			if p.Logical+p.Length == e.Logical && p.End() == e.Physical {
				p.Length += e.Length
				continue
			}
		}
		out = append(out, e)
	}
	return out
}

// Path is Of for a path.
func Path(path string, size int64) ([]Extent, error) {
	f, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	defer f.Close()
	return Of(f, size)
}
