package main

import (
	"fmt"
	"os"
	"syscall"
	"unsafe"
)

// The macOS pseudo-terminal ioctls (sys/ttycom.h).
const (
	tiocptygrant = 0x20007454
	tiocptyunlk  = 0x20007452
	tiocptygname = 0x40807453 // a 128-byte buffer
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
	ioctl := func(req uintptr, arg unsafe.Pointer) error {
		if _, _, e := syscall.Syscall(syscall.SYS_IOCTL, uintptr(fd), req, uintptr(arg)); e != 0 {
			return e
		}
		return nil
	}
	if err := ioctl(tiocptygrant, nil); err != nil {
		m.Close()
		return nil, nil, fmt.Errorf("TIOCPTYGRANT: %v", err)
	}
	if err := ioctl(tiocptyunlk, nil); err != nil {
		m.Close()
		return nil, nil, fmt.Errorf("TIOCPTYUNLK: %v", err)
	}
	var name [128]byte
	if err := ioctl(tiocptygname, unsafe.Pointer(&name[0])); err != nil {
		m.Close()
		return nil, nil, fmt.Errorf("TIOCPTYGNAME: %v", err)
	}
	n := 0
	for n < len(name) && name[n] != 0 {
		n++
	}
	sname := string(name[:n])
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
// read-only, as the scan's statfs seam reads it (MNT_NOATIME, MNT_RDONLY).
func noatimeOrReadOnly(path string) bool {
	var st syscall.Statfs_t
	if err := syscall.Statfs(path, &st); err != nil {
		return false
	}
	return st.Flags&(0x10000000|0x1) != 0
}
