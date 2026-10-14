//go:build linux

package devstat

import (
	"bytes"
	"fmt"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"syscall"
	"time"
)

// sysDisk reads a disk's counters from /sys/block/<disk>/stat, the same
// shape as IOKit's statistics (spec v6.2 5.16): reads, merged reads, sectors
// read, ms reading, writes, merged writes, sectors written, ms writing, ...
// Linux keeps no error or retry counts there.
type sysDisk struct {
	stat string
	info Info
}

// ForPath finds the whole disk under path, from its device number, through
// /sys/dev/block. It reads only that disk's counters.
func ForPath(path string) (Source, error) {
	var st syscall.Stat_t
	if err := syscall.Stat(path, &st); err != nil {
		return nil, err
	}
	dev := uint64(st.Dev)
	major := (dev>>8)&0xfff | (dev>>32)&^0xfff
	minor := dev&0xff | (dev>>12)&^0xff
	if major == 0 {
		return nil, fmt.Errorf("not on a block device (device %d:%d)", major, minor)
	}
	real, err := filepath.EvalSymlinks(fmt.Sprintf("/sys/dev/block/%d:%d", major, minor))
	if err != nil {
		return nil, err
	}
	disk := real
	if _, err := os.Stat(filepath.Join(real, "partition")); err == nil {
		disk = filepath.Dir(real) // a partition: its disk is the folder above
	}
	read := func(name string) string {
		b, _ := os.ReadFile(filepath.Join(disk, name))
		return strings.TrimSpace(string(b))
	}
	d := &sysDisk{stat: filepath.Join(disk, "stat"), info: Info{
		Name:  filepath.Base(disk),
		Model: read("device/model"),
	}}
	// The rotational bit is the driver's opinion, not a measurement: USB
	// bridges and some RAID controllers say 1 for everything (hence
	// --medium-src and --medium-dst).
	switch read("queue/rotational") {
	case "1":
		d.info.Medium = "Rotational"
	case "0":
		d.info.Medium = "Solid State"
	}
	if kb, err := strconv.ParseInt(read("queue/max_sectors_kb"), 10, 64); err == nil && kb > 0 {
		d.info.MaxRead = kb << 10
	}
	if _, err := d.Stats(); err != nil {
		return nil, err
	}
	return d, nil
}

func (d *sysDisk) Info() Info { return d.info }

func (d *sysDisk) Stats() (Stats, error) {
	b, err := os.ReadFile(d.stat)
	if err != nil {
		return Stats{}, err
	}
	f := bytes.Fields(b)
	if len(f) < 8 {
		return Stats{}, fmt.Errorf("%s: unexpected stat", d.info.Name)
	}
	n := func(i int) uint64 {
		v, _ := strconv.ParseUint(string(f[i]), 10, 64)
		return v
	}
	return Stats{
		ReadOps: n(0), ReadBytes: n(2) * 512, ReadTime: time.Duration(n(3)) * time.Millisecond,
		WriteOps: n(4), WriteBytes: n(6) * 512, WriteTime: time.Duration(n(7)) * time.Millisecond,
	}, nil
}

func (d *sysDisk) Close() {}
