//go:build linux

package sysmem

import (
	"bufio"
	"errors"
	"os"
	"strconv"
	"strings"
)

func read() (free, avail int64, err error) {
	f, err := os.Open("/proc/meminfo")
	if err != nil {
		return 0, 0, err
	}
	defer f.Close()
	found := 0
	sc := bufio.NewScanner(f)
	for sc.Scan() {
		k, v, ok := strings.Cut(sc.Text(), ":")
		if !ok {
			continue
		}
		n, err := strconv.ParseInt(strings.TrimSpace(strings.TrimSuffix(strings.TrimSpace(v), "kB")), 10, 64)
		if err != nil {
			continue
		}
		switch k {
		case "MemFree":
			free, found = n<<10, found+1
		case "MemAvailable":
			avail, found = n<<10, found+1
		}
	}
	if found < 2 {
		return 0, 0, errors.New("MemFree or MemAvailable missing")
	}
	return free, avail, nil
}
