//go:build !darwin && !(linux && (amd64 || arm64))

package copier

import "os"

func noCache(f *os.File) {}
