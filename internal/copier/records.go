package copier

// Records (spec v6.2 5.10 to 5.14, 6.1): extended attributes, hashes, the
// yellow tag, and the problem state.
//
// Every file qclone copies gets a hash record (package revfs): a salt, the
// salted SHA-256 and BLAKE3 of its data, and, with a signing key, a Secure
// Enclave signature of the two. The hashes come from the stream: each chunk
// is hashed as it's written, when it's the next one in the file; a chunk
// that arrives ahead of its turn (reads finish out of order) is held in RAM
// until its turn, within a budget, and past the budget the rest of the file
// is hashed by reading the part back before it's installed. The destination
// and the source get the same record. A source that already carries a
// current record lends it its salt, so what's read can be checked against
// what was there (5.14); a mismatch goes to the mismatch file.
//
// Source extended attributes are copied to the destination (all but the
// record's own, which is written fresh). Anything not finished wears
// Finder's yellow tag: a directory from when it first has something to copy
// in it until everything in it is done, and a file's part from when it's
// created until it's installed whole.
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

	"qclone/internal/plan"
	"qclone/internal/revfs"
	"qclone/internal/sign"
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

// fileHash is a file's hashes, fed from the stream.
type fileHash struct {
	mu   sync.Mutex
	h    *revfs.Hasher
	held map[int64][]byte
	lost bool // a chunk couldn't be held: the rest is read back from the part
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

// keepXattr says which source attributes are copied: all but the record's own
// (written fresh); on Linux, only user. names (the others need privileges, or
// are another system's, such as com.apple.).
func keepXattr(name string) bool {
	if revfs.Ours(name) {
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

// readSourceRecord returns the record a source file carries, if it describes
// the file as it is now.
func (e *Engine) readSourceRecord(path string, size int64, mtime time.Time, res time.Duration) *revfs.Record {
	r, err := revfs.Read(path)
	if err != nil || r == nil || !r.Fresh(size, mtime, res) {
		return nil
	}
	return r
}

// unchangedByHash applies the skip rule once size and modification time
// match (5.12): when both sides carry current records with the same salt, the
// hashes must match too; otherwise size and time decide, as in v5.
func (e *Engine) unchangedByHash(f *file, dst string, dfi os.FileInfo) bool {
	if f.srcRec == nil {
		return true
	}
	d := e.readSourceRecord(dst, dfi.Size(), dfi.ModTime(), e.dstRes)
	if d == nil || d.Salt != f.srcRec.Salt {
		return true // hashes that can't be compared without reading data
	}
	if d.SameHash(f.srcRec) {
		return true
	}
	e.hashDiffers.Add(1)
	return false
}

// startHash readies f's hashing: the source's salt when it has a current
// record (so the two can be compared), else a new one.
func (e *Engine) startHash(f *file) error {
	salt := [32]byte{}
	if f.srcRec != nil {
		salt = f.srcRec.Salt
	} else {
		var err error
		if salt, err = revfs.NewSalt(); err != nil {
			return err
		}
	}
	f.hash = &fileHash{h: revfs.NewHasher(salt)}
	// What an earlier run wrote can only be hashed by reading it back.
	f.hash.lost = f.resuming
	return nil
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
	switch at := fh.h.Len(); {
	case off == at:
		fh.h.Write(b)
		for {
			next, ok := fh.held[fh.h.Len()]
			if !ok {
				break
			}
			delete(fh.held, fh.h.Len())
			e.held.Add(-int64(len(next)))
			fh.h.Write(next)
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
		e.dropHeld(fh) // written twice: start over from the part
	}
}

func (e *Engine) dropHeld(fh *fileHash) {
	fh.lost = true
	for k, v := range fh.held {
		e.held.Add(-int64(len(v)))
		delete(fh.held, k)
	}
}

// finishHash completes f's hashes from the part (read back from where the
// stream stopped, or all of it), and returns its record, unsigned. With
// verify, the whole part is read back past the cache and hashed again, and
// must match what was hashed from the stream.
func (e *Engine) finishHash(f *file, df *os.File, verify bool) (*revfs.Record, error) {
	fh := f.hash
	fh.mu.Lock()
	defer fh.mu.Unlock()
	streamed := !fh.lost && fh.h.Len() == f.size
	if !streamed {
		if fh.lost {
			fh.h = revfs.NewHasher(fh.h.Record(f.mtime).Salt)
		}
		if err := hashFrom(fh.h, df, fh.h.Len(), f.size); err != nil {
			return nil, err
		}
		e.readBack.Add(1)
	}
	e.dropHeld(fh)
	rec := fh.h.Record(f.mtime)
	if verify {
		v := revfs.NewHasher(rec.Salt)
		if err := hashFrom(v, df, 0, f.size); err != nil {
			return nil, err
		}
		got := v.Record(f.mtime)
		if streamed && !got.SameHash(rec) {
			return nil, errVerify
		}
		e.verified.Add(1)
		rec = got
	}
	return rec, nil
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

// signRecord signs r with the run's key, reusing the source's signature when
// it's for the same hashes and checks under this key (so an unchanged file
// costs the enclave nothing).
func (e *Engine) signRecord(f *file, r *revfs.Record) {
	s := e.opt.Signer
	if s == nil {
		return
	}
	id := s.KeyID()
	if p := f.srcRec; p != nil && p.Signed() && p.SameHash(r) && bytes.Equal(p.KeyID, id) && sign.Verify(s.Public(), r.Message(), p.Sig) {
		r.KeyID, r.Sig = p.KeyID, p.Sig
		e.sigReused.Add(1)
		return
	}
	t0 := time.Now()
	sig, err := s.Sign(r.Message())
	if err != nil {
		if e.signFailed.Add(1) == 1 {
			e.logErr("sign", f.src, fmt.Errorf("couldn't sign the hashes (the record is written unsigned; so are later ones that fail): %v", err))
		}
		return
	}
	e.signed.Add(1)
	e.signTime.Add(int64(time.Since(t0)))
	r.KeyID, r.Sig = id, sig
}

// checkSource compares what was read with the source's own record (5.14):
// they share a salt, so a difference means the data changed under the same
// size and time. It goes to the mismatch file and the display's red line.
// The copy goes on with what was read; the source's record is left as it is.
func (e *Engine) checkSource(f *file, r *revfs.Record) bool {
	if f.srcRec == nil || f.srcRec.SameHash(r) {
		return true
	}
	e.mismatches.Add(1)
	if e.opt.Mismatches != nil {
		e.opt.Mismatches.Log("hash", f.src, fmt.Errorf("what was read doesn't match the hashes the source carries (%s): its data changed without its size or modification time changing; copied as read, and the source's record left as it was", f.srcRec))
	}
	return false
}

// srcRecordJob is a record waiting to be written to a source file.
type srcRecordJob struct {
	path  string
	size  int64
	mtime time.Time
	rec   *revfs.Record
}

// sourceRecord gives the source file the record the destination got, unless
// it already has it, or its disk has a problem. With a spinning source the
// writes wait for the end of the run, so the head never leaves the data for
// the catalog mid-sweep.
func (e *Engine) sourceRecord(f *file, r *revfs.Record) {
	if f.srcRec != nil && f.srcRec.Equal(r) {
		e.srcHad.Add(1)
		return
	}
	j := srcRecordJob{path: f.src, size: f.size, mtime: f.mtime, rec: r}
	if e.srcHDD {
		e.mu.Lock()
		e.srcLater = append(e.srcLater, j)
		e.mu.Unlock()
		return
	}
	e.writeSourceRecord(j)
}

func (e *Engine) writeSourceRecord(j srcRecordJob) {
	if e.srcProblem.on.Load() {
		e.srcHeld.Add(1)
		return
	}
	// Only if the source is still the version that was copied.
	fi, err := os.Lstat(j.path)
	if err != nil || !fi.Mode().IsRegular() || fi.Size() != j.size || !fi.ModTime().Equal(j.mtime) {
		e.srcHeld.Add(1)
		return
	}
	if err := revfs.Write(j.path, j.rec); err != nil {
		// A read-only source, or one that refuses attributes: a skip, not an error.
		if e.srcRefused.Add(1) == 1 && e.opt.Errors != nil {
			e.opt.Errors.Note("source", j.path, fmt.Sprintf("the hash record couldn't be written to the source (%v); not an error: the copy has it. The summary counts the rest", err))
		}
		return
	}
	e.srcWritten.Add(1)
}

// writeSourceRecordsLater writes the records a spinning source waited for.
func (e *Engine) writeSourceRecordsLater() {
	e.mu.Lock()
	jobs := e.srcLater
	e.srcLater = nil
	e.mu.Unlock()
	for _, j := range jobs {
		e.writeSourceRecord(j)
	}
}

// finishRecord does a finished part's attributes before it's installed:
// hashes, the source's attributes, the record, and the yellow tag (off,
// unless the file has unreadable ranges filled with zeros, or its source was
// yellow). It returns the record, or nil when the file gets none (holes).
func (e *Engine) finishRecord(f *file, df *os.File, bad ranges) (*revfs.Record, error) {
	if err := e.copyXattrs(f, f.tmp); err != nil {
		e.logErr("xattr", f.src, fmt.Errorf("extended attributes not all copied: %v", err))
	}
	if len(bad) > 0 {
		e.tagAdd(f.tmp) // still not finished: zeros stand in for what couldn't be read
		return nil, nil
	}
	rec, err := e.finishHash(f, df, e.opt.Verify)
	if err != nil {
		return nil, err
	}
	rec.Size = f.size
	f.mismatch = !e.checkSource(f, rec)
	e.signRecord(f, rec) // the destination's record certifies what was read, either way
	if err := revfs.Write(f.tmp, rec); err != nil {
		e.logErr("xattr", f.src, fmt.Errorf("the hash record couldn't be written: %v", err))
	}
	e.tagRemove(f.tmp, e.srcYellow(f))
	return rec, nil
}

// afterInstall gives the source its record and counts the file finished in
// its directory.
func (e *Engine) afterInstall(f *file, rec *revfs.Record, whole bool) {
	if rec != nil && !f.mismatch {
		e.sourceRecord(f, rec)
	}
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

// srcRes is how finely the file system of source root i keeps times.
func (e *Engine) srcRes(i int) time.Duration {
	e.mu.Lock()
	defer e.mu.Unlock()
	if e.srcResBy == nil {
		e.srcResBy = map[int]time.Duration{}
	}
	r, ok := e.srcResBy[i]
	if !ok {
		r = revfs.Resolution(e.plan.Roots[i].Src)
		e.srcResBy[i] = r
	}
	return r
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
