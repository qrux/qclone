package scan

import (
	"fmt"
	"syscall"
)

const noatimeFlag = 0 // macOS has no O_NOATIME

func statExtra(st *syscall.Stat_t) string {
	return fmt.Sprintf("ctime=%d birth=%d flags=%#x", st.Ctimespec.Nano(), st.Birthtimespec.Nano(), st.Flags)
}

func setDev(st *syscall.Stat_t, dev uint64) { st.Dev = int32(dev) }
