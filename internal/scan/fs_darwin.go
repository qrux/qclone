//go:build darwin

package scan

/*
#include <sys/resource.h>

// The process's policy for dataless files (iCloud Drive and other File
// Provider placeholders): don't materialize them, so reading one can't make
// macOS download it into the tree (5.2.7).
static int qs_nomaterialize(void) {
	return setiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, IOPOL_SCOPE_PROCESS, IOPOL_MATERIALIZE_DATALESS_FILES_OFF);
}
*/
import "C"

import (
	"syscall"

	"qclone/internal/plan"
)

const (
	mntRdonly  = 0x00000001
	mntNoatime = 0x10000000
	sfDataless = 0x40000000 // SF_DATALESS in st_flags
)

func statMeta(st *syscall.Stat_t) meta {
	return meta{dev: uint64(st.Dev), ino: st.Ino, nlink: uint32(st.Nlink), size: st.Size,
		mtime: st.Mtimespec.Nano(), ctime: st.Ctimespec.Nano(), flags: st.Flags}
}

func dataless(m meta) bool { return m.flags&sfDataless != 0 }

func cstr(b []int8) string {
	out := make([]byte, 0, len(b))
	for _, c := range b {
		if c == 0 {
			break
		}
		out = append(out, byte(c))
	}
	return string(out)
}

func statfs(path string) (Volume, error) {
	var fs syscall.Statfs_t
	if err := syscall.Statfs(path, &fs); err != nil {
		return Volume{}, err
	}
	v := Volume{Type: cstr(fs.Fstypename[:]), MountPoint: cstr(fs.Mntonname[:]),
		NoAtime: fs.Flags&mntNoatime != 0, ReadOnly: fs.Flags&mntRdonly != 0}
	v.CanClone = v.Type == "apfs"
	if v.Type == "" {
		v.Type = plan.FSType(path)
	}
	return v, nil
}

// noMaterialize turns off materializing dataless files for this process.
func noMaterialize() error {
	if C.qs_nomaterialize() != 0 {
		return syscall.EINVAL
	}
	return nil
}

// remountCommand is how to remount a volume noatime (5.3.4).
func remountCommand(quotedMount string) string { return "sudo mount -u -o noatime " + quotedMount }
