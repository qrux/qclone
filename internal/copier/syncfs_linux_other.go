//go:build linux && !amd64 && !arm64

package copier

const sysSyncfs = 0 // not looked up: fall back to fsync
