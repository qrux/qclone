// Package xattr reads and writes extended attributes on files and
// directories (never following a symlink), the same way on macOS and Linux.
package xattr

import (
	"errors"
	"sort"
)

// ErrNotSupported: the file system has no extended attributes.
var ErrNotSupported = errors.New("extended attributes not supported here")

// Get returns the value of name on path. IsMissing(err) when it isn't set.
func Get(path, name string) ([]byte, error) {
	for size := 256; ; {
		buf := make([]byte, size)
		n, err := get(path, name, buf)
		if err == errRange {
			if n, err = get(path, name, nil); err != nil {
				return nil, err
			}
			size = n + 64 // it may grow between the calls
			continue
		}
		if err != nil {
			return nil, err
		}
		return buf[:n], nil
	}
}

// List returns the names set on path, sorted.
func List(path string) ([]string, error) {
	for size := 1024; ; {
		buf := make([]byte, size)
		n, err := list(path, buf)
		if err == errRange {
			if n, err = list(path, nil); err != nil {
				return nil, err
			}
			size = n + 256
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

// Set sets name on path to value.
func Set(path, name string, value []byte) error { return set(path, name, value) }

// Remove removes name from path; it's not an error if it wasn't set.
func Remove(path, name string) error {
	if err := remove(path, name); err != nil && !IsMissing(err) {
		return err
	}
	return nil
}

// Copy copies every attribute of src that keep accepts (all, if keep is nil)
// to dst. It goes on past one that can't be copied (on Linux, a security. or
// trusted. name an ordinary user can't set) and returns the first error.
func Copy(src, dst string, keep func(name string) bool) error {
	names, err := List(src)
	if err != nil {
		if errors.Is(err, ErrNotSupported) {
			return nil
		}
		return err
	}
	var first error
	for _, n := range names {
		if keep != nil && !keep(n) {
			continue
		}
		v, err := Get(src, n)
		if err == nil {
			err = Set(dst, n, v)
		}
		if err != nil && !IsMissing(err) && first == nil {
			first = err
		}
	}
	return first
}
