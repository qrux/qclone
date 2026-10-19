// Package xattrnames lists the names of an entry's extended attributes, and
// does nothing else: no value is read, and nothing is set or removed (a test
// checks the source). The scan counts v6.2's records with it, by name alone
// (spec qclone-v7.3 5.14.2, 5.14.8). A symlink's own attributes are listed,
// never its target's.
package xattrnames

import (
	"errors"
	"sort"
)

// ErrNotSupported: the file system has no extended attributes.
var ErrNotSupported = errors.New("extended attributes not supported here")

// List returns the names set on path, sorted (none, and ErrNotSupported,
// where the file system has no attributes).
func List(path string) ([]string, error) {
	for size := 1024; ; {
		buf := make([]byte, size)
		n, err := list(path, buf)
		if err == errRange {
			if n, err = list(path, nil); err != nil {
				return nil, err
			}
			size = n + 256 // it may grow between the calls
			continue
		}
		if err != nil {
			return nil, err
		}
		var names []string
		start := 0
		for i, c := range buf[:n] {
			if c == 0 {
				if i > start {
					names = append(names, string(buf[start:i]))
				}
				start = i + 1
			}
		}
		sort.Strings(names)
		return names, nil
	}
}
