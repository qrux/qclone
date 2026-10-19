package scan

import (
	"fmt"
	"syscall"
)

const noatimeFlag = 0x40000 // O_NOATIME

func statExtra(st *syscall.Stat_t) string { return fmt.Sprintf("ctime=%d", st.Ctim.Nano()) }

func setDev(st *syscall.Stat_t, dev uint64) { st.Dev = dev }
