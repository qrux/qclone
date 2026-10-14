package plan

import (
	"io/fs"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"unicode"
	"unicode/utf8"
)

// Sort is the order a walk takes each folder's entries in.
type Sort int

const (
	// SortDirent is the file system's own order.
	SortDirent Sort = iota
	// SortBytes compares names byte by byte, files and folders interleaved
	// in one list, descending into a folder where it falls: the unix layout
	// (and v5's --order dfs).
	SortBytes
	// SortFinder takes a folder's own files first, in Finder's name order,
	// as one run, then its folders in the same order, each descended into:
	// the finder layout.
	SortFinder
)

func (s Sort) entries(ents []fs.DirEntry) []fs.DirEntry {
	switch s {
	case SortBytes:
		sort.Slice(ents, func(a, b int) bool { return ents[a].Name() < ents[b].Name() })
	case SortFinder:
		var files, dirs []fs.DirEntry
		for _, e := range ents {
			if e.IsDir() {
				dirs = append(dirs, e)
			} else {
				files = append(files, e)
			}
		}
		ents = append(finderSorted(files), finderSorted(dirs)...)
	}
	return ents
}

func finderSorted(ents []fs.DirEntry) []fs.DirEntry {
	if len(ents) < 2 {
		return ents
	}
	names := make([]string, len(ents))
	for i, e := range ents {
		names[i] = e.Name()
	}
	out := make([]fs.DirEntry, len(ents))
	for i, k := range FinderOrder(names) {
		out[i] = ents[k]
	}
	return out
}

// Layout is the order files land on the destination (spec v6.2 5.9).
type Layout int

const (
	// LayoutUnix: names compared byte by byte, files and folders
	// interleaved (what find and tar do).
	LayoutUnix Layout = iota
	// LayoutFinder: each folder's own files in Finder's name order, as one
	// run, then its folders, so arrowing through a folder in Finder (and
	// QuickLook) reads one run of the disk.
	LayoutFinder
)

// ParseLayout reads --layout.
func ParseLayout(s string) (Layout, error) {
	switch s {
	case "unix":
		return LayoutUnix, nil
	case "finder":
		return LayoutFinder, nil
	}
	return 0, &badLayout{s}
}

type badLayout struct{ s string }

func (b *badLayout) Error() string { return `--layout must be finder or unix, not "` + b.s + `"` }

func (l Layout) String() string { return [...]string{"unix", "finder"}[l] }

// Sort is the walk order that gives the layout.
func (l Layout) Sort() Sort {
	if l == LayoutFinder {
		return SortFinder
	}
	return SortBytes
}

// DefaultLayout is the layout for a destination on a file system of this
// type: finder on APFS and HFS+, unix on the rest (ext*, btrfs, xfs, ...).
func DefaultLayout(fstype string) Layout {
	switch fstype {
	case "apfs", "hfs":
		return LayoutFinder
	}
	return LayoutUnix
}

// lessFinder is Finder's name order where the system's own compare isn't
// there (off macOS): letter case ignored, runs of digits compared by value
// (IMG_2 before IMG_10), and bytes to break a tie.
func lessFinder(a, b string) bool {
	i, j := 0, 0
	for i < len(a) && j < len(b) {
		ca, cb := a[i], b[j]
		if isDigit(ca) && isDigit(cb) {
			si, sj := i, j
			for i < len(a) && isDigit(a[i]) {
				i++
			}
			for j < len(b) && isDigit(b[j]) {
				j++
			}
			na, nb := strings.TrimLeft(a[si:i], "0"), strings.TrimLeft(b[sj:j], "0")
			if len(na) != len(nb) {
				return len(na) < len(nb)
			}
			if na != nb {
				return na < nb
			}
			continue
		}
		ra, wa := utf8.DecodeRuneInString(a[i:])
		rb, wb := utf8.DecodeRuneInString(b[j:])
		la, lb := unicode.ToLower(ra), unicode.ToLower(rb)
		if la != lb {
			return la < lb
		}
		i += wa
		j += wb
	}
	if (len(a) - i) != (len(b) - j) {
		return len(a)-i < len(b)-j
	}
	return a < b
}

func isDigit(c byte) bool { return c >= '0' && c <= '9' }

// Existing is path, or the nearest folder above it that exists: where a
// destination not made yet will be.
func Existing(path string) string {
	for {
		if _, err := os.Stat(path); err == nil {
			return path
		}
		parent := filepath.Dir(path)
		if parent == path {
			return path
		}
		path = parent
	}
}
