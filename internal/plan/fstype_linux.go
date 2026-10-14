//go:build linux

package plan

import "syscall"

// FSType names the file system holding path, from its magic number.
func FSType(path string) string {
	var fs syscall.Statfs_t
	if syscall.Statfs(path, &fs) != nil {
		return ""
	}
	switch uint32(fs.Type) {
	case 0xEF53:
		return "ext4" // ext2, ext3 and ext4 share it
	case 0x58465342:
		return "xfs"
	case 0x9123683E:
		return "btrfs"
	case 0x482b:
		return "hfsplus"
	case 0x2011BAB0:
		return "exfat"
	case 0x4d44:
		return "vfat"
	case 0x01021994:
		return "tmpfs"
	}
	return "other"
}
