// Package tag puts Finder's yellow tag on an item while qclone is still
// copying it, and takes it off when the item is done. It adds and removes
// only that tag: any other tag the item has is left as it is, and an item
// that already had a yellow tag of its own (copied from the source) keeps it.
//
// The tag is only a display. Whether a file is finished is still decided
// from qclone's own state (part, map, .bad marker, size and time).
//
// On Linux there's no Finder, and com.apple. names can't be set there, so
// nothing is done (spec v6.2 5.10.6, open).
package tag

import (
	"runtime"
	"strings"

	"qclone/internal/xattr"
)

// Attr is the attribute Finder keeps an item's tags in.
const Attr = "com.apple.metadata:_kMDItemUserTags"

// yellow is Finder's own yellow tag: its name, a newline, its color (5).
const yellow = "Yellow\n5"

// Enabled: tags mean something here.
var Enabled = runtime.GOOS == "darwin"

func isYellow(t string) bool { return t == "Yellow" || strings.HasPrefix(t, "Yellow\n") }

// HasYellow says whether tags already hold a yellow tag.
func HasYellow(tags []string) bool {
	for _, t := range tags {
		if isYellow(t) {
			return true
		}
	}
	return false
}

// Read returns path's tags (none if it has none).
func Read(path string) ([]string, error) {
	b, err := xattr.Get(path, Attr)
	if err != nil {
		if xattr.IsMissing(err) {
			return nil, nil
		}
		return nil, err
	}
	return decodeTags(b)
}

// Add puts the yellow tag on path, beside any tags it has. It does nothing
// when path already has one, or when its tags can't be read (they're left
// alone rather than risk losing them).
func Add(path string) error {
	if !Enabled {
		return nil
	}
	tags, err := Read(path)
	if err != nil || HasYellow(tags) {
		return err
	}
	return xattr.Set(path, Attr, encodeTags(append(tags, yellow)))
}

// Remove takes the yellow tag off path, unless keep (the item's source had a
// yellow tag of its own). Other tags stay; with none left, the attribute goes.
func Remove(path string, keep bool) error {
	if !Enabled || keep {
		return nil
	}
	tags, err := Read(path)
	if err != nil || !HasYellow(tags) {
		return err
	}
	var rest []string
	for _, t := range tags {
		if !isYellow(t) {
			rest = append(rest, t)
		}
	}
	if len(rest) == 0 {
		return xattr.Remove(path, Attr)
	}
	return xattr.Set(path, Attr, encodeTags(rest))
}

// Decode reads tags from the attribute's value.
func Decode(b []byte) ([]string, error) { return decodeTags(b) }

// Encode is the attribute's value for tags, as Finder writes it (each tag's
// name, then a newline and its color number when it has one).
func Encode(tags []string) []byte { return encodeTags(tags) }
