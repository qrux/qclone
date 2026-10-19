package copier

// Attributes (spec v6.2 5.10, 6.1, as amended by qclone-v7.3 section 6):
// extended attributes, --verify, the yellow tag, and the problem state.
//
// Copy mode writes no hash record and reads none: v6.2's user.qrux.revfs.*
// records are gone (7.3 section 6), and a file already at the destination is
// skipped by size and modification time alone, as in v5. With --verify each
// file's bytes are hashed with unkeyed BLAKE3 as they're written (in order,
// holding a chunk that arrives ahead of its turn within a budget), the part
// is read back past the cache and hashed again, and the two must match. The
// hashes live in memory only.
//
// Source extended attributes are copied to the destination, all but the old
// records' (recordPrefix), so no copy made now carries one. Anything not
// finished wears Finder's yellow tag: a directory from when it first has
// something to copy in it until everything in it is done, and a file's part
// from when it's created until it's installed whole.
//
// A disk enters the problem state, for the rest of the run, on: a read
// error; its own error or retry counters moving; a read past the stall line;
// skip-ahead firing; SMART pending sectors; or --rescue (the source). In it,
// qclone writes nothing to that disk. A destination in the problem state
// stops the run.

import (
	"bytes"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"time"

	"qclone/internal/blake3"
	"qclone/internal/plan"
	"qclone/internal/sysmem"
	"qclone/internal/tag"
	"qclone/internal/xattr"
)

// holdBudget is the most out-of-order chunk data held in RAM, in all, for
// hashing from the stream.
const holdBudget = 64 << 20

// stallLine is how long a read may take before its disk is taken to have a
// problem (6.1): on a spinning disk a healthy read with its seek takes 10-30
// ms, and a weak sector shows as every read in flight stalling for the
// drive's own retries, which take seconds.
const defaultStallLine = 500 * time.Millisecond

// recordPrefix starts the names of v6.2's hash records. Copy mode never
// copies one (keepXattr), and never reads or writes one.
const recordPrefix = "user.qrux.revfs."

// fileHash is a file's --verify hash, fed from the stream.
type fileHash struct {
	mu   sync.Mutex
	h    *blake3.Hasher
	n    int64 // bytes hashed so far
	held map[int64][]byte
	lost bool // a chunk couldn't be held: there's nothing to compare the read-back with
}

func (fh *fileHash) write(b []byte) {
	fh.h.Write(b)
	fh.n += int64(len(b))
}

// problem is a disk's sticky problem state.
type problem struct {
	on  atomic.Bool
	why atomic.Value // string: the first reason
}

func (p *problem) set(why string) bool {
	if p.on.CompareAndSwap(false, true) {
		p.why.Store(why)
		return true
	}
	return false
}

func (p *problem) reason() string {
	if s, ok := p.why.Load().(string); ok {
		return s
	}
	return ""
}

// srcTrouble puts the source in the problem state: nothing more is written to it.
func (e *Engine) srcTrouble(why string) { e.srcProblem.set(why) }

// dstTrouble puts the destination in the problem state, which stops the run:
// qclone never writes to a disk that has a problem.
func (e *Engine) dstTrouble(why string) {
	if e.dstProblem.set(why) {
		e.logErr("stop", e.plan.Dst, fmt.Errorf("the destination has a problem (%s); stopping: qclone doesn't write to a disk with a problem", why))
		if c := e.stopRun; c != nil {
			c()
		}
	}
}

// diskError: an error that says the disk itself failed, not the request.
func diskError(err error) bool {
	return errors.Is(err, syscall.EIO) || errors.Is(err, syscall.ENXIO) || errors.Is(err, syscall.ENODEV)
}

// keepXattr says which source attributes are copied: all but v6.2's hash
// records (recordPrefix); on Linux, only user. names (the others need
// privileges, or are another system's, such as com.apple.).
func keepXattr(name string) bool {
	if strings.HasPrefix(name, recordPrefix) {
		return false
	}
	return runtime.GOOS != "linux" || strings.HasPrefix(name, "user.")
}

// syncXattrs copies src's attributes to dst, setting only those that differ,
// so a rerun over an unchanged directory writes nothing.
func syncXattrs(src, dst string) error {
	names, err := xattr.List(src)
	if err != nil {
		if errors.Is(err, xattr.ErrNotSupported) {
			return nil
		}
		return err
	}
	var first error
	for _, n := range names {
		if !keepXattr(n) {
			continue
		}
		v, err := xattr.Get(src, n)
		if err != nil {
			continue
		}
		if have, err := xattr.Get(dst, n); err == nil && bytes.Equal(have, v) {
			continue
		}
		if err := xattr.Set(dst, n, v); err != nil && first == nil {
			first = err
		}
	}
	return first
}

// ownYellow: the source item has a yellow tag of its own, which the copy keeps.
func ownYellow(src string) bool {
	tags, err := tag.Read(src)
	return err == nil && tag.HasYellow(tags)
}

// dirState follows one destination directory for its yellow tag.
type dirState struct {
	dst, src string
	parent   *dirState
	pending  int  // children not finished: files to copy, and directories not done
	tagged   bool // it wears the yellow tag
	done     bool
	keep     bool // the source directory has a yellow tag of its own
}

// dirFor returns the state of the destination directory dst, making it if
// it's new (parent first). src is its source, when there is one.
func (e *Engine) dirFor(dst, src string) *dirState {
	e.dirMu.Lock()
	defer e.dirMu.Unlock()
	return e.dirForLocked(dst, src)
}

func (e *Engine) dirForLocked(dst, src string) *dirState {
	if d := e.dirByDst[dst]; d != nil {
		if d.src == "" && src != "" {
			d.src = src
		}
		return d
	}
	d := &dirState{dst: dst, src: src}
	if dst != e.plan.Dst {
		if parent := filepath.Dir(dst); parent != dst {
			d.parent = e.dirForLocked(parent, "")
		}
	}
	e.dirByDst[dst] = d
	return d
}

// pendingUp: d has one more unfinished child. The first one tags it, and
// makes it an unfinished child of its parent.
func (e *Engine) pendingUp(d *dirState) {
	if d == nil {
		return
	}
	e.dirMu.Lock()
	var tagNow []*dirState
	for ; d != nil; d = d.parent {
		d.pending++
		if d.pending > 1 || d.done {
			break
		}
		if !d.tagged {
			d.tagged = true
			tagNow = append(tagNow, d)
		}
	}
	e.dirMu.Unlock()
	for _, d := range tagNow {
		if d.src != "" {
			d.keep = ownYellow(d.src)
		}
		e.tagAdd(d.dst)
	}
}

// pendingDown: one of d's children finished. Once the walk is over, a
// directory with nothing unfinished in it is done: its tag comes off, and it
// counts as finished in its parent.
func (e *Engine) pendingDown(d *dirState) {
	if d == nil {
		return
	}
	e.dirMu.Lock()
	var untag []*dirState
	for ; d != nil; d = d.parent {
		d.pending--
		if d.pending > 0 || !e.walkOver || d.done {
			break
		}
		d.done = true
		untag = append(untag, d)
	}
	e.dirMu.Unlock()
	for _, d := range untag {
		e.tagRemove(d.dst, d.keep)
	}
}

// walkEnded marks the walk over and finishes every directory already empty
// of work, deepest first (parents follow through pendingDown).
func (e *Engine) walkEnded() {
	e.dirMu.Lock()
	e.walkOver = true
	var ready []*dirState
	for _, d := range e.dirByDst {
		if d.tagged && d.pending == 0 && !d.done {
			ready = append(ready, d)
		}
	}
	e.dirMu.Unlock()
	for _, d := range ready {
		// pendingDown's own count: a done child takes one off its parent.
		e.dirMu.Lock()
		if d.done || d.pending != 0 {
			e.dirMu.Unlock()
			continue
		}
		d.done = true
		p := d.parent
		e.dirMu.Unlock()
		e.tagRemove(d.dst, d.keep)
		if p != nil {
			e.pendingDown(p)
		}
	}
}

func (e *Engine) tagAdd(path string) {
	if !tag.Enabled || e.dstProblem.on.Load() {
		return
	}
	if e.ordered != nil && !e.direct.Load() {
		e.ordered.metaLater(func() { tag.Add(path) })
		return
	}
	tag.Add(path)
}

func (e *Engine) tagRemove(path string, keep bool) {
	if !tag.Enabled || e.dstProblem.on.Load() {
		return
	}
	if e.ordered != nil && !e.direct.Load() {
		e.ordered.metaLater(func() { tag.Remove(path, keep) })
		return
	}
	tag.Remove(path, keep)
}

// startHash readies f's --verify hash, unkeyed BLAKE3 of its bytes as they're
// written. Without --verify nothing is hashed. What an earlier run wrote can
// only be hashed by reading it back, so a resumed file isn't hashed from the
// stream.
func (e *Engine) startHash(f *file) {
	if !e.opt.Verify {
		return
	}
	f.hash = &fileHash{h: blake3.New(), lost: f.resuming}
}

// feed hashes a chunk just written at off, if it's next; one that's ahead of
// its turn is held while the budget allows.
func (e *Engine) feed(f *file, off int64, b []byte) {
	fh := f.hash
	if fh == nil || len(b) == 0 {
		return
	}
	fh.mu.Lock()
	defer fh.mu.Unlock()
	if fh.lost {
		return
	}
	switch at := fh.n; {
	case off == at:
		fh.write(b)
		for {
			next, ok := fh.held[fh.n]
			if !ok {
				break
			}
			delete(fh.held, fh.n)
			e.held.Add(-int64(len(next)))
			fh.write(next)
		}
	case off > at:
		if e.held.Add(int64(len(b))) > holdBudget {
			e.held.Add(-int64(len(b)))
			e.dropHeld(fh)
			return
		}
		if fh.held == nil {
			fh.held = map[int64][]byte{}
		}
		fh.held[off] = append([]byte(nil), b...)
	default:
		e.dropHeld(fh) // written twice: nothing to compare the read-back with
	}
}

func (e *Engine) dropHeld(fh *fileHash) {
	fh.lost = true
	for k, v := range fh.held {
		e.held.Add(-int64(len(v)))
		delete(fh.held, k)
	}
}

// verifyPart is --verify for one finished part: it's read back past the
// cache and hashed, and must match what was hashed from the stream. When the
// stream couldn't be hashed in order (reads too far out of order for the
// hold, or a resumed file), the part is still read back, with nothing to
// compare it to. Both hashes live in memory only.
func (e *Engine) verifyPart(f *file, df *os.File) error {
	fh := f.hash
	if fh == nil {
		return nil
	}
	if e.beforeVerify != nil {
		e.beforeVerify(f.show, df)
	}
	fh.mu.Lock()
	defer fh.mu.Unlock()
	streamed := !fh.lost && fh.n == f.size
	var want [32]byte
	if streamed {
		fh.h.Sum(want[:0])
	}
	e.dropHeld(fh)
	h := blake3.New()
	if err := hashFrom(h, df, 0, f.size); err != nil {
		return err
	}
	var got [32]byte
	h.Sum(got[:0])
	if streamed && got != want {
		return errVerify
	}
	e.verified.Add(1)
	return nil
}

var errVerify = errors.New("what was read back from the destination doesn't match what was written (--verify): not installed")

// hashFrom hashes [from, to) of f.
func hashFrom(h io.Writer, f *os.File, from, to int64) error {
	if from >= to {
		return nil
	}
	_, err := io.Copy(h, io.NewSectionReader(f, from, to-from))
	return err
}

// finishAttrs does a finished part's attributes before it's installed: the
// source's attributes, --verify, and the yellow tag (off, unless the file has
// unreadable ranges filled with zeros, or its source was yellow).
func (e *Engine) finishAttrs(f *file, df *os.File, bad ranges) error {
	if err := e.copyXattrs(f, f.tmp); err != nil {
		e.logErr("xattr", f.src, fmt.Errorf("extended attributes not all copied: %v", err))
	}
	if len(bad) > 0 {
		e.tagAdd(f.tmp) // still not finished: zeros stand in for what couldn't be read
		return nil
	}
	if err := e.verifyPart(f, df); err != nil {
		return err
	}
	e.tagRemove(f.tmp, e.srcYellow(f))
	return nil
}

// afterInstall counts an installed file finished in its directory, when it's
// whole (not installed with zeros by --rescue).
func (e *Engine) afterInstall(f *file, whole bool) {
	if whole {
		e.pendingDown(f.dir)
	}
}

// writeFailed fails f's copy; a write the disk itself failed puts the
// destination in the problem state, which stops the run.
func (e *Engine) writeFailed(f *file, err error) {
	f.fail("write", err)
	if diskError(err) {
		e.dstTrouble(fmt.Sprintf("a write failed: %v", err))
	}
}

// walkSort is the walk's order: the layout's, for a destination that takes
// files in order (a spinning one); otherwise --order's, as in v5.
func (e *Engine) walkSort() plan.Sort {
	if e.ordered != nil {
		return e.opt.Layout.Sort()
	}
	if e.opt.Order == plan.OrderDirent {
		return plan.SortDirent
	}
	return plan.SortBytes
}

func profileName(hdd bool) string {
	if hdd {
		return "hdd"
	}
	return "ssd"
}

// setProfiles decides how each side is treated (spec v6.2 5.1): spinning or
// solid state, from what each disk says (a source is spinning if any of its
// disks is), unless --medium-src or --medium-dst says otherwise. A disk that
// says nothing counts as solid state, as in v5. A spinning destination gets
// the ordered writer and its reorder buffer.
func (e *Engine) setProfiles() {
	var srcSaid, dstSaid bool
	for _, w := range e.devs {
		rot := w.view.Info.Medium == "Rotational"
		said := w.view.Info.Medium != ""
		if w.role != "dest" {
			e.srcHDD = e.srcHDD || rot
			srcSaid = srcSaid || said
		}
		if w.role != "source" {
			e.dstHDD = e.dstHDD || rot
			dstSaid = dstSaid || said
		}
	}
	how := func(said bool) string {
		if said {
			return "from the disk"
		}
		return "not known"
	}
	e.srcHow, e.dstHow = how(srcSaid), how(dstSaid)
	if m := e.opt.SrcMedium; m != "" {
		e.srcHDD, e.srcHow = m == "hdd", "set"
	}
	if m := e.opt.DstMedium; m != "" {
		e.dstHDD, e.dstHow = m == "hdd", "set"
	}
	if e.srcHDD {
		e.sw = &sweeper{el: newElevator(), settleSlots: make(chan struct{}, 32)}
		e.sw.skipSize.Store(skipStart)
	}
	if !e.dstHDD {
		return
	}
	ram := e.opt.Buffer
	if ram <= 0 {
		ram = sysmem.Default()
	}
	if ram <= 0 {
		ram = 1 << 30
	}
	var sc *scratch
	if e.opt.Scratch != "" {
		var err error
		if sc, err = newScratch(e.opt.Scratch); err != nil {
			e.startErr = fmt.Errorf("the scratch folder: %v", err)
		}
	}
	e.ordered = newOrderedWriter(e, ram, sc)
}

// srcAttrs is a source file's extended attributes, read during the walk.
// With a spinning source they're kept, so installing a file never sends the
// head back to the catalog mid-sweep (5.3.2). A file whose attributes come
// to more than cacheXattrs isn't kept; it's read again when installed.
type srcAttrs struct {
	names  []string
	values [][]byte
	yellow bool
}

const cacheXattrs = 1 << 20

// cacheSourceXattrs reads f's attributes now, while the walk is in the
// catalog (a spinning source only).
func (e *Engine) cacheSourceXattrs(f *file) {
	names, err := xattr.List(f.src)
	if err != nil {
		return
	}
	a := &srcAttrs{}
	var total int
	for _, n := range names {
		if !keepXattr(n) {
			continue
		}
		v, err := xattr.Get(f.src, n)
		if err != nil {
			continue
		}
		if total += len(v); total > cacheXattrs {
			return
		}
		a.names = append(a.names, n)
		a.values = append(a.values, v)
		if n == tag.Attr {
			a.yellow = ownYellowIn(v)
		}
	}
	f.attrs = a
}

func ownYellowIn(b []byte) bool {
	tags, err := tag.Decode(b)
	return err == nil && tag.HasYellow(tags)
}

// copyXattrs gives dst f's source attributes: from the walk's copy when
// there is one, else read now.
func (e *Engine) copyXattrs(f *file, dst string) error {
	a := f.attrs
	if a == nil {
		return syncXattrs(f.src, dst)
	}
	var first error
	for i, n := range a.names {
		if have, err := xattr.Get(dst, n); err == nil && bytes.Equal(have, a.values[i]) {
			continue
		}
		if err := xattr.Set(dst, n, a.values[i]); err != nil && first == nil {
			first = err
		}
	}
	return first
}

// srcYellow: f's source has a yellow tag of its own.
func (e *Engine) srcYellow(f *file) bool {
	if f.attrs != nil {
		return f.attrs.yellow
	}
	return ownYellow(f.src)
}
