//go:build !darwin && !linux

package main

import (
	"errors"
	"os"
)

// openPTY isn't written for this system; the terminal tests skip.
func openPTY() (master, slave *os.File, err error) {
	return nil, nil, errors.New("no pseudo-terminal helper for this system")
}

// noatimeOrReadOnly can't tell here; the noatime refusal tests skip.
func noatimeOrReadOnly(path string) bool { return true }
