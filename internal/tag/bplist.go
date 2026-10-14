package tag

import (
	"encoding/binary"
	"errors"
	"unicode/utf16"
)

// Finder keeps an item's tags in one attribute, a binary property list
// holding an array of strings ("Yellow\n5": the name, a newline, the color's
// number). This file reads and writes just that shape; anything else is an
// error, and the caller then leaves the item's tags alone.

var errShape = errors.New("tags: not a binary property list holding an array of strings")

func decodeTags(b []byte) ([]string, error) {
	if len(b) < 8+32 || string(b[:8]) != "bplist00" {
		return nil, errShape
	}
	t := b[len(b)-32:]
	offSize, refSize := int(t[6]), int(t[7])
	nObj := binary.BigEndian.Uint64(t[8:])
	top := binary.BigEndian.Uint64(t[16:])
	table := binary.BigEndian.Uint64(t[24:])
	if offSize < 1 || offSize > 8 || refSize < 1 || refSize > 8 || nObj == 0 || nObj > 1<<16 || top >= nObj ||
		table >= uint64(len(b)) || table+nObj*uint64(offSize) > uint64(len(b)-32) {
		return nil, errShape
	}
	uint := func(p []byte) uint64 {
		var v uint64
		for _, c := range p {
			v = v<<8 | uint64(c)
		}
		return v
	}
	offset := func(i uint64) (int, bool) {
		o := uint(b[table+i*uint64(offSize) : table+(i+1)*uint64(offSize)])
		return int(o), o >= 8 && o < table
	}
	// length reads an object's count: in its low nibble, or an int that follows.
	length := func(o int) (n, start int, ok bool) {
		n, start = int(b[o]&0x0f), o+1
		if n != 0x0f {
			return n, start, true
		}
		if start >= len(b) || b[start]>>4 != 0x1 {
			return 0, 0, false
		}
		w := 1 << (b[start] & 0x0f)
		if start+1+w > len(b) || w > 8 {
			return 0, 0, false
		}
		return int(uint(b[start+1 : start+1+w])), start + 1 + w, true
	}
	o, ok := offset(top)
	if !ok || b[o]>>4 != 0xA {
		return nil, errShape
	}
	n, start, ok := length(o)
	if !ok || start+n*refSize > int(table) {
		return nil, errShape
	}
	out := make([]string, 0, n)
	for i := 0; i < n; i++ {
		ref := uint(b[start+i*refSize : start+(i+1)*refSize])
		if ref >= nObj {
			return nil, errShape
		}
		so, ok := offset(ref)
		if !ok {
			return nil, errShape
		}
		k, s, ok := length(so)
		if !ok {
			return nil, errShape
		}
		switch b[so] >> 4 {
		case 0x5: // ASCII
			if s+k > int(table) {
				return nil, errShape
			}
			out = append(out, string(b[s:s+k]))
		case 0x6: // UTF-16, big-endian
			if s+2*k > int(table) {
				return nil, errShape
			}
			u := make([]uint16, k)
			for j := range u {
				u[j] = binary.BigEndian.Uint16(b[s+2*j:])
			}
			out = append(out, string(utf16.Decode(u)))
		default:
			return nil, errShape
		}
	}
	return out, nil
}

func encodeTags(tags []string) []byte {
	b := []byte("bplist00")
	refSize := 1
	if len(tags)+1 > 255 {
		refSize = 2
	}
	putLen := func(marker byte, n int) {
		if n < 15 {
			b = append(b, marker|byte(n))
			return
		}
		b = append(b, marker|0x0f)
		switch {
		case n < 1<<8:
			b = append(b, 0x10, byte(n))
		case n < 1<<16:
			b = append(b, 0x11, byte(n>>8), byte(n))
		default:
			b = append(b, 0x12, byte(n>>24), byte(n>>16), byte(n>>8), byte(n))
		}
	}
	putRef := func(r int) {
		if refSize == 2 {
			b = append(b, byte(r>>8))
		}
		b = append(b, byte(r))
	}
	offsets := []int{len(b)}
	putLen(0xA0, len(tags))
	for i := range tags {
		putRef(i + 1)
	}
	for _, s := range tags {
		offsets = append(offsets, len(b))
		ascii := true
		for i := 0; i < len(s); i++ {
			if s[i] >= 0x80 {
				ascii = false
				break
			}
		}
		if ascii {
			putLen(0x50, len(s))
			b = append(b, s...)
			continue
		}
		u := utf16.Encode([]rune(s))
		putLen(0x60, len(u))
		for _, c := range u {
			b = append(b, byte(c>>8), byte(c))
		}
	}
	table := len(b)
	offSize := 1
	for table >= 1<<(8*offSize) {
		offSize++
	}
	for _, o := range offsets {
		for k := offSize - 1; k >= 0; k-- {
			b = append(b, byte(o>>(8*k)))
		}
	}
	var t [32]byte
	t[6], t[7] = byte(offSize), byte(refSize)
	binary.BigEndian.PutUint64(t[8:], uint64(len(offsets)))
	binary.BigEndian.PutUint64(t[16:], 0)
	binary.BigEndian.PutUint64(t[24:], uint64(table))
	return append(b, t[:]...)
}
