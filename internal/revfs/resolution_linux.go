//go:build linux

package revfs

import (
	"syscall"
	"time"
)

// Resolution is how finely the file system holding path keeps modification
// times. xfs and btrfs keep nanoseconds. ext4 does too, unless it was made
// with 128-byte inodes (ext2 and ext3 often were), which keep whole seconds,
// and that can't be told from here: ext* counts as whole seconds, which only
// loosens the match to the same second for files whose times have no
// fraction left. FAT keeps two seconds.
func Resolution(path string) time.Duration {
	var fs syscall.Statfs_t
	if syscall.Statfs(path, &fs) != nil {
		return time.Nanosecond
	}
	switch fs.Type {
	case 0xEF53: // ext2, ext3, ext4
		return time.Second
	case 0x4d44, 0x2011BAB0: // msdos, exfat
		return 2 * time.Second
	}
	return time.Nanosecond
}
