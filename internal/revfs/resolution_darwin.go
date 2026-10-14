//go:build darwin

package revfs

import (
	"syscall"
	"time"
)

// Resolution is how finely the file system holding path keeps modification
// times: whole seconds on HFS+, two seconds on FAT and exFAT, nanoseconds on
// APFS and anything else.
func Resolution(path string) time.Duration {
	var fs syscall.Statfs_t
	if syscall.Statfs(path, &fs) != nil {
		return time.Nanosecond
	}
	b := make([]byte, 0, len(fs.Fstypename))
	for _, c := range fs.Fstypename {
		if c == 0 {
			break
		}
		b = append(b, byte(c))
	}
	switch string(b) {
	case "hfs":
		return time.Second
	case "msdos", "exfat":
		return 2 * time.Second
	}
	return time.Nanosecond
}
