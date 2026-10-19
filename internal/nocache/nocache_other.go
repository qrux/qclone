//go:build !darwin && !(linux && (amd64 || arm64))

package nocache

import "os"

func Set(f *os.File) {}
