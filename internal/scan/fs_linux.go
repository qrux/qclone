//go:build linux

package scan

import (
	"bufio"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"syscall"

	"qclone/internal/plan"
)

const (
	stRdonly  = 0x1
	stNoatime = 0x400
)

func statMeta(st *syscall.Stat_t) meta {
	return meta{dev: uint64(st.Dev), ino: st.Ino, nlink: uint32(st.Nlink), size: st.Size,
		mtime: st.Mtim.Nano(), ctime: st.Ctim.Nano()}
}

func dataless(meta) bool { return false } // no dataless files on Linux

func statfs(path string) (Volume, error) {
	var fs syscall.Statfs_t
	if err := syscall.Statfs(path, &fs); err != nil {
		return Volume{}, err
	}
	v := Volume{Type: plan.FSType(path), NoAtime: fs.Flags&stNoatime != 0, ReadOnly: fs.Flags&stRdonly != 0}
	v.CanClone = uint32(fs.Type) == 0x9123683E || uint32(fs.Type) == 0x58465342 // Btrfs, XFS
	v.MountPoint = mountPoint(path)
	return v, nil
}

// mountPoint is the mount point in /proc/self/mountinfo with the longest
// path that is a prefix of path's absolute, symlink-resolved path and whose
// major:minor is path's st_dev; if none matches, path's highest ancestor
// (itself included) on the same device, by lstat (5.3.4).
func mountPoint(path string) string {
	abs, err := filepath.Abs(path)
	if err != nil {
		return path
	}
	if r, err := filepath.EvalSymlinks(abs); err == nil {
		abs = r
	}
	var st syscall.Stat_t
	if syscall.Stat(abs, &st) != nil {
		return abs
	}
	dev := uint64(st.Dev)
	major, minor := (dev>>8)&0xfff|(dev>>32)&^0xfff, dev&0xff|(dev>>12)&^0xff
	best := ""
	if f, err := os.Open("/proc/self/mountinfo"); err == nil {
		sc := bufio.NewScanner(f)
		for sc.Scan() {
			fields := strings.Fields(sc.Text())
			if len(fields) < 5 {
				continue
			}
			mm := strings.SplitN(fields[2], ":", 2)
			if len(mm) != 2 {
				continue
			}
			ma, _ := strconv.ParseUint(mm[0], 10, 64)
			mi, _ := strconv.ParseUint(mm[1], 10, 64)
			mp := unescapeMount(fields[4])
			if ma == major && mi == minor && (abs == mp || strings.HasPrefix(abs, strings.TrimSuffix(mp, "/")+"/")) && len(mp) > len(best) {
				best = mp
			}
		}
		f.Close()
	}
	if best != "" {
		return best
	}
	top := abs
	for cur := abs; ; {
		parent := filepath.Dir(cur)
		if parent == cur {
			break
		}
		var ps syscall.Stat_t
		if syscall.Lstat(parent, &ps) != nil || uint64(ps.Dev) != dev {
			break
		}
		top, cur = parent, parent
	}
	return top
}

// unescapeMount undoes mountinfo's octal escapes (\040 for a space, ...).
func unescapeMount(s string) string {
	if !strings.Contains(s, `\`) {
		return s
	}
	var b strings.Builder
	for i := 0; i < len(s); i++ {
		if s[i] == '\\' && i+3 < len(s) {
			if n, err := strconv.ParseUint(s[i+1:i+4], 8, 8); err == nil {
				b.WriteByte(byte(n))
				i += 3
				continue
			}
		}
		b.WriteByte(s[i])
	}
	return b.String()
}

func noMaterialize() error { return nil }

func remountCommand(quotedMount string) string { return "sudo mount -o remount,noatime " + quotedMount }
