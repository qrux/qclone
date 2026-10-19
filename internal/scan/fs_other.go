//go:build !darwin && !linux

package scan

import (
	"errors"
	"syscall"
)

func statMeta(st *syscall.Stat_t) meta { return meta{nlink: 1} }
func dataless(meta) bool               { return false }
func statfs(path string) (Volume, error) {
	return Volume{}, errors.New("not supported here")
}
func noMaterialize() error                     { return nil }
func remountCommand(quotedMount string) string { return "mount -o noatime " + quotedMount }
