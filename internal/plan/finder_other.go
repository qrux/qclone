//go:build !darwin

package plan

import "sort"

// FinderOrder returns the indexes of names in Finder's name order, as near
// as lessFinder comes off macOS.
func FinderOrder(names []string) []int {
	out := make([]int, len(names))
	for i := range out {
		out[i] = i
	}
	sort.SliceStable(out, func(a, b int) bool { return lessFinder(names[out[a]], names[out[b]]) })
	return out
}
