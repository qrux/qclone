//go:build !darwin && !linux

package revfs

import "time"

// Resolution: nanoseconds, where nothing better is known.
func Resolution(path string) time.Duration { return time.Nanosecond }
