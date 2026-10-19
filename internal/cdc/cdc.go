// Package cdc is qclone's content-defined chunker: FastCDC with normalized
// chunking at level 2, cut-point skipping, a 16 KiB minimum, a 64 KiB normal
// size and a 256 KiB maximum. The reference definition is spec qclone-v7.3
// 5.8 (and 5.21.4 for the mask study's candidates); this package is written
// from that text, and RevFS must cut identically, since the scan predicts
// RevFS's deduplication from these cuts.
//
// The chunker streams: its state carries across buffers, so the cuts don't
// depend on how a file is read. Each file starts with a fresh state (Reset),
// and a chunk never spans two files. Chunk names (unkeyed BLAKE3-256 of each
// chunk) are the caller's job, with internal/blake3.
package cdc

// The chunk sizes, in bytes (spec 5.8.4). A chunk cut by the test is Min to
// Max-1 bytes; one cut at Max is exactly Max; the last chunk of a file can be
// shorter than Min.
const (
	Min    = 16384
	Normal = 65536
	Max    = 262144
)

// Gear is the gear hash's table: 256 values from splitmix64, the same table
// RevFS's chunker has always used (spec 5.8.4).
var Gear = gearTable()

func gearTable() (g [256]uint64) {
	x := uint64(0x9E3779B97F4A7C15)
	for i := range g {
		x += 0x9E3779B97F4A7C15
		z := x
		z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9
		z = (z ^ (z >> 27)) * 0x94D049BB133111EB
		g[i] = z ^ (z >> 31)
	}
	return
}

// Spread returns the 64-bit mask with bit 16 + floor(j*48/k) set for each j
// from 0 to k-1 (bit 0 is the least significant): k one bits spread as evenly
// as integers allow over bits 16 to 63. k must be 1 to 48.
func Spread(k int) uint64 {
	var m uint64
	for j := 0; j < k; j++ {
		m |= 1 << (16 + j*48/k)
	}
	return m
}

// The pinned masks: MaskS (18 bits) tests the bytes before Normal, MaskL (14
// bits) those at and after it.
var (
	MaskS = Spread(18) // 0x2525252525250000
	MaskL = Spread(14) // 0x1224491224490000
)

// Params is a pair of masks. Everything else (table, sizes, skip, cut
// convention, end of input) is fixed.
type Params struct {
	MaskS, MaskL uint64
}

// Default is the pinned configuration, spread-nc2.
var Default = Params{MaskS, MaskL}

// Candidate is one configuration the mask study (spec 5.21) measures.
type Candidate struct {
	Name string
	Params
}

// Candidates are the mask study's configurations, in the spec's fixed order
// (5.21.4). The first is Default.
var Candidates = []Candidate{
	{"spread-nc2", Params{0x2525252525250000, 0x1224491224490000}},
	{"spread-nc1", Params{0x2492924949250000, 0x1249124912490000}},
	{"high-nc2", Params{0xffffc00000000000, 0xfffc000000000000}},
	{"high-nc1", Params{0xffff800000000000, 0xfffe000000000000}},
	{"low-nc2", Params{0x000000000003ffff, 0x0000000000003fff}},
	{"low-nc1", Params{0x000000000001ffff, 0x0000000000007fff}},
}

// Cut says how a chunk ended.
type Cut uint8

const (
	ByTest Cut = iota + 1 // the hash test passed on the byte after the chunk
	ByMax                 // the chunk reached Max bytes
	ByEnd                 // the file ended
)

func (c Cut) String() string {
	switch c {
	case ByTest:
		return "test"
	case ByMax:
		return "max"
	case ByEnd:
		return "end"
	}
	return "none"
}

// Chunker finds the cuts in one file's bytes at a time, fed in buffers of any
// size. The zero value isn't usable; call New.
type Chunker struct {
	h      uint64 // the gear hash over the hashed bytes of the current chunk
	i      int    // bytes already in the current chunk
	ms, ml uint64
}

// New returns a chunker with the masks p, ready for a file's first byte.
func New(p Params) *Chunker {
	return &Chunker{ms: p.MaskS, ml: p.MaskL}
}

// Reset starts a new file: it drops the current chunk's state.
func (c *Chunker) Reset() { c.h, c.i = 0, 0 }

// Pending is the number of bytes in the current, unfinished chunk. At the end
// of a file, a nonzero Pending is the file's last chunk (cut ByEnd); zero
// means the file ended on a cut, or was empty.
func (c *Chunker) Pending() int { return c.i }

// Next scans b, the file's next bytes, and returns how many bytes of b
// complete the current chunk (the cut falls after b[n-1]) and how it was cut,
// ByTest or ByMax. The chunker then starts the next chunk at b[n], and the
// caller calls Next again on b[n:]. When b holds no cut, all of b joins the
// current chunk and Next returns -1, 0.
//
// n can be 0: when the chunk is cut by the test on b's first byte, the chunk
// ended with the previous buffer. A test cut falls before the byte whose hash
// passed, which starts the next chunk (spec 5.8.4); that byte is left in b for
// the next call, which counts it as the new chunk's first byte.
func (c *Chunker) Next(b []byte) (n int, how Cut) {
	i := c.i
	p := 0 // position in b of the next byte to look at
	// Cut-point skipping: the first Min bytes of a chunk aren't hashed.
	if i < Min {
		if k := Min - i; k < len(b) {
			p, i = k, Min
		} else {
			c.i += len(b)
			return -1, 0
		}
	}
	// From here on, the byte at position q of b is byte base+q of the chunk.
	base := i - p
	h := c.h

	// Bytes before Normal, against MaskS.
	if lim := min(len(b), Normal-base); p < lim {
		ms := c.ms
		for k, x := range b[p:lim] {
			h = h<<1 + Gear[x]
			if h&ms == 0 {
				c.h, c.i = 0, 0
				return p + k, ByTest
			}
		}
		p = lim
	}
	// Bytes from Normal to Max-1, against MaskL.
	lim := min(len(b), Max-base)
	if p < lim {
		ml := c.ml
		for k, x := range b[p:lim] {
			h = h<<1 + Gear[x]
			if h&ml == 0 {
				c.h, c.i = 0, 0
				return p + k, ByTest
			}
		}
		p = lim
	}
	if base+p == Max {
		c.h, c.i = 0, 0
		return p, ByMax
	}
	c.h, c.i = h, base+len(b)
	return -1, 0
}

// Cuts chunks the whole of data, one file's bytes, with the masks p, and
// returns the end offset of every chunk in order, the last chunk included.
// Empty data has no chunks.
func Cuts(data []byte, p Params) []int {
	var out []int
	c := New(p)
	off := 0
	for {
		n, _ := c.Next(data[off:])
		if n < 0 {
			break
		}
		off += n
		out = append(out, off)
	}
	if c.Pending() > 0 {
		out = append(out, len(data))
	}
	return out
}
