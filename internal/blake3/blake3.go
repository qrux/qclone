// Package blake3 is the BLAKE3 hash (32-byte output, unkeyed), written from
// the specification's reference implementation so qclone needs no third-party
// module. It's portable Go with no assembly and no use of BLAKE3's tree for
// parallelism: about 715 MB/s on an M2 Max, a quarter of SHA-256's speed
// there (Go's SHA-256 uses the CPU's SHA instructions). qclone hashes many
// files at once, so that is per file, not in all.
package blake3

import (
	"encoding/binary"
	"hash"
)

// Size is the length of a BLAKE3 hash in bytes.
const Size = 32

const (
	blockLen = 64
	chunkLen = 1024

	chunkStart = 1 << 0
	chunkEnd   = 1 << 1
	parent     = 1 << 2
	root       = 1 << 3
)

var iv = [8]uint32{0x6A09E667, 0xBB67AE85, 0x3C6EF372, 0xA54FF53A, 0x510E527F, 0x9B05688C, 0x1F83D9AB, 0x5BE0CD19}

func words(b []byte, m *[16]uint32) {
	for i := range m {
		m[i] = binary.LittleEndian.Uint32(b[4*i:])
	}
}

func first8(s [16]uint32) (cv [8]uint32) {
	copy(cv[:], s[:8])
	return
}

// output is a compression not yet done: a chunk's last block, or a parent.
type output struct {
	cv      [8]uint32
	block   [16]uint32
	counter uint64
	n       uint32
	flags   uint32
}

func (o *output) chainingValue() [8]uint32 {
	return first8(compress(&o.cv, &o.block, o.counter, o.n, o.flags))
}

func (o *output) rootBytes(out []byte) {
	s := compress(&o.cv, &o.block, 0, o.n, o.flags|root)
	for i := 0; i < Size/4; i++ {
		binary.LittleEndian.PutUint32(out[4*i:], s[i])
	}
}

type chunkState struct {
	cv         [8]uint32
	counter    uint64
	block      [blockLen]byte
	blockN     int
	compressed int
}

func newChunk(counter uint64) chunkState { return chunkState{cv: iv, counter: counter} }

func (c *chunkState) len() int { return blockLen*c.compressed + c.blockN }

func (c *chunkState) startFlag() uint32 {
	if c.compressed == 0 {
		return chunkStart
	}
	return 0
}

func (c *chunkState) update(b []byte) {
	var m [16]uint32
	for len(b) > 0 {
		// A full block is compressed only when more input follows: the last
		// block of a chunk is compressed with chunkEnd by output.
		if c.blockN == blockLen {
			words(c.block[:], &m)
			c.cv = first8(compress(&c.cv, &m, c.counter, blockLen, c.startFlag()))
			c.compressed++
			c.blockN = 0
		}
		n := copy(c.block[c.blockN:], b)
		c.blockN += n
		b = b[n:]
	}
}

func (c *chunkState) output() output {
	var o output
	var full [blockLen]byte
	copy(full[:], c.block[:c.blockN])
	words(full[:], &o.block)
	o.cv, o.counter, o.n = c.cv, c.counter, uint32(c.blockN)
	o.flags = c.startFlag() | chunkEnd
	return o
}

func parentOutput(l, r [8]uint32) output {
	o := output{cv: iv, n: blockLen, flags: parent}
	copy(o.block[:8], l[:])
	copy(o.block[8:], r[:])
	return o
}

// Hasher is a BLAKE3 hash in progress. It implements hash.Hash.
type Hasher struct {
	chunk chunkState
	stack [][8]uint32
}

// New returns a BLAKE3 hasher.
func New() *Hasher { return &Hasher{chunk: newChunk(0)} }

var _ hash.Hash = (*Hasher)(nil)

// Sum256 is the BLAKE3 hash of b.
func Sum256(b []byte) (out [Size]byte) {
	h := New()
	h.Write(b)
	h.Sum(out[:0])
	return
}

// Write adds b to the hash; it never fails.
func (h *Hasher) Write(b []byte) (int, error) {
	n := len(b)
	for len(b) > 0 {
		if h.chunk.len() == chunkLen {
			o := h.chunk.output()
			cv := o.chainingValue()
			total := h.chunk.counter + 1
			// Merge completed subtrees: one parent per trailing zero bit of
			// the number of chunks so far.
			for total&1 == 0 {
				cv = first8(compress(&iv, parentBlock(h.stack[len(h.stack)-1], cv), 0, blockLen, parent))
				h.stack = h.stack[:len(h.stack)-1]
				total >>= 1
			}
			h.stack = append(h.stack, cv)
			h.chunk = newChunk(h.chunk.counter + 1)
		}
		k := min(chunkLen-h.chunk.len(), len(b))
		h.chunk.update(b[:k])
		b = b[k:]
	}
	return n, nil
}

func parentBlock(l, r [8]uint32) *[16]uint32 {
	var m [16]uint32
	copy(m[:8], l[:])
	copy(m[8:], r[:])
	return &m
}

// Sum appends the hash to b without changing the state.
func (h *Hasher) Sum(b []byte) []byte {
	o := h.chunk.output()
	for i := len(h.stack) - 1; i >= 0; i-- {
		o = parentOutput(h.stack[i], o.chainingValue())
	}
	var out [Size]byte
	o.rootBytes(out[:])
	return append(b, out[:]...)
}

// Reset starts over.
func (h *Hasher) Reset() { *h = Hasher{chunk: newChunk(0), stack: h.stack[:0]} }

// Size is 32.
func (h *Hasher) Size() int { return Size }

// BlockSize is 64.
func (h *Hasher) BlockSize() int { return blockLen }
