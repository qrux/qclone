package main

import (
	"fmt"
	"os"
	"syscall"
	"unsafe"
)

// openPTY opens a pseudo-terminal pair: the master for the test to read,
// the slave to give the child as its controlling terminal. Both are opened
// blocking (through syscall.Open, so os.NewFile leaves them out of the
// poller) and with O_NOCTTY, so the test's own process never takes the
// terminal.
func openPTY() (master, slave *os.File, err error) {
	fd, err := syscall.Open("/dev/ptmx", syscall.O_RDWR|syscall.O_NOCTTY|syscall.O_CLOEXEC, 0)
	if err != nil {
		return nil, nil, err
	}
	m := os.NewFile(uintptr(fd), "/dev/ptmx")
	var unlock int32
	if _, _, e := syscall.Syscall(syscall.SYS_IOCTL, uintptr(fd), syscall.TIOCSPTLCK, uintptr(unsafe.Pointer(&unlock))); e != 0 {
		m.Close()
		return nil, nil, fmt.Errorf("TIOCSPTLCK: %v", e)
	}
	var n uint32
	if _, _, e := syscall.Syscall(syscall.SYS_IOCTL, uintptr(fd), syscall.TIOCGPTN, uintptr(unsafe.Pointer(&n))); e != 0 {
		m.Close()
		return nil, nil, fmt.Errorf("TIOCGPTN: %v", e)
	}
	sname := fmt.Sprintf("/dev/pts/%d", n)
	sfd, err := syscall.Open(sname, syscall.O_RDWR|syscall.O_NOCTTY|syscall.O_CLOEXEC, 0)
	if err != nil {
		m.Close()
		return nil, nil, err
	}
	s := os.NewFile(uintptr(sfd), sname)
	setWinsize(m, 40, 120)
	return m, s, nil
}

// setWinsize gives the terminal a size, as a real one has.
func setWinsize(f *os.File, rows, cols uint16) {
	ws := struct{ Row, Col, X, Y uint16 }{rows, cols, 0, 0}
	syscall.Syscall(syscall.SYS_IOCTL, f.Fd(), uintptr(syscall.TIOCSWINSZ), uintptr(unsafe.Pointer(&ws)))
}

// noatimeOrReadOnly reports whether path's volume is mounted noatime or
// read-only, as the scan's statfs seam reads it (ST_NOATIME, ST_RDONLY).
func noatimeOrReadOnly(path string) bool {
	var st syscall.Statfs_t
	if err := syscall.Statfs(path, &st); err != nil {
		return false
	}
	return st.Flags&(1024|1) != 0
}
