package scan

import (
	"encoding/binary"
	"sync"
	"sync/atomic"
)

// entry is one distinct chunk: the first 16 bytes of its BLAKE3 name, its
// length, its owner (the file with the smallest canonical key that holds it)
// and where in the owner its original occurrence is (5.13.1). 32 bytes, and
// no pointers, so the garbage collector never walks the index.
type entry struct {
	name  [16]byte
	n     uint32 // 0: the slot is empty (a chunk is never empty)
	owner uint32 // a file id (fileTable)
	off   int64
}

const entrySize = 32

// index is the chunk index: 256 shards by the name's first byte, each its
// own open-addressing table kept at most 75% full, each with its own lock,
// so concurrent disk groups don't serialize on it (5.6.3).
type index struct {
	shards   [256]shard
	bytes    atomic.Int64 // memory held by the tables
	distinct atomic.Int64 // entries, for the display
}

type shard struct {
	mu    sync.Mutex
	slots []entry
	used  int
}

func newIndex() *index {
	x := &index{}
	for i := range x.shards {
		x.shards[i].slots = make([]entry, 64)
	}
	x.bytes.Store(256 * 64 * entrySize)
	return x
}

// find returns the slot for name: its entry, or the empty slot it would go
// in. The caller holds the shard's lock.
func (sh *shard) find(name *[16]byte) *entry {
	mask := uint64(len(sh.slots) - 1)
	i := binary.LittleEndian.Uint64(name[8:]) & mask
	for {
		e := &sh.slots[i]
		if e.n == 0 || e.name == *name {
			return e
		}
		i = (i + 1) & mask
	}
}

// grow doubles the table once it's 75% full.
func (x *index) grow(sh *shard) {
	if (sh.used+1)*4 <= len(sh.slots)*3 {
		return
	}
	old := sh.slots
	sh.slots = make([]entry, 2*len(old))
	for i := range old {
		if old[i].n != 0 {
			*sh.find(&old[i].name) = old[i]
		}
	}
	x.bytes.Add(int64(len(old)) * entrySize)
}

// What apply did with one chunk occurrence.
const (
	applyNew  = iota // a new chunk: this file owns it
	applyTook        // this file now owns it; the old owner's occurrence is a duplicate
	applyDup         // this occurrence is a duplicate (of an owner with a smaller key, or of the file itself)
)

// apply puts one chunk occurrence of file id (canonical key key), at offset
// off and length n, in the index (5.11.8), and says what it was. For
// applyTook, oldOwner and oldOff are the previous owner and its occurrence;
// for applyDup, oldOwner is the owner.
func (x *index) apply(name *[16]byte, n uint32, id uint32, key uint64, off int64, keyOf func(uint32) uint64) (what int, oldOwner uint32, oldOff int64) {
	sh := &x.shards[name[0]]
	sh.mu.Lock()
	defer sh.mu.Unlock()
	e := sh.find(name)
	if e.n == 0 {
		x.grow(sh)
		e = sh.find(name)
		*e = entry{name: *name, n: n, owner: id, off: off}
		sh.used++
		x.distinct.Add(1)
		return applyNew, 0, 0
	}
	if e.owner != id && keyOf(e.owner) > key {
		oldOwner, oldOff = e.owner, e.off
		e.owner, e.off = id, off
		return applyTook, oldOwner, oldOff
	}
	return applyDup, e.owner, 0
}

// add puts a chunk in the index if it isn't there (the mask study counts
// distinct chunks only).
func (x *index) add(name *[16]byte, n uint32) {
	sh := &x.shards[name[0]]
	sh.mu.Lock()
	if e := sh.find(name); e.n == 0 {
		x.grow(sh)
		*sh.find(name) = entry{name: *name, n: n}
		sh.used++
		x.distinct.Add(1)
	}
	sh.mu.Unlock()
}

// each calls fn for every entry; nothing may change the index meanwhile.
func (x *index) each(fn func(e *entry)) {
	for i := range x.shards {
		sh := &x.shards[i]
		for k := range sh.slots {
			if sh.slots[k].n != 0 {
				fn(&sh.slots[k])
			}
		}
	}
}

// fileTable numbers the files, for the index's owners: an id is the order a
// file was found in, and looking one up takes no lock.
type fileTable struct {
	mu     sync.Mutex
	n      atomic.Uint32
	blocks [1 << 16]atomic.Pointer[[1 << 16]*fileRec]
}

func (t *fileTable) add(f *fileRec) uint32 {
	t.mu.Lock()
	defer t.mu.Unlock()
	id := t.n.Load()
	b := t.blocks[id>>16].Load()
	if b == nil {
		b = new([1 << 16]*fileRec)
		t.blocks[id>>16].Store(b)
	}
	b[id&0xffff] = f
	t.n.Add(1)
	return id
}

func (t *fileTable) get(id uint32) *fileRec { return t.blocks[id>>16].Load()[id&0xffff] }

func (t *fileTable) len() int { return int(t.n.Load()) }
