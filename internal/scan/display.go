package scan

import (
	"fmt"
	"io"
	"runtime"
	"strings"
	"time"

	"qclone/internal/ui"
)

func numCPU() int { return runtime.GOMAXPROCS(0) }

// display is the running status on the terminal (5.17.3): a block redrawn
// in place once a second, or with --plain a line every 10 seconds. It shows
// counts, never a file's name. With no terminal it does nothing.
type display struct {
	s     *Scan
	quit  chan struct{}
	done  chan struct{}
	lines int
}

func (s *Scan) startDisplay() *display {
	d := &display{s: s, quit: make(chan struct{}), done: make(chan struct{})}
	if s.opt.Term == nil {
		close(d.done)
		return d
	}
	go d.run()
	return d
}

func (d *display) run() {
	defer close(d.done)
	every := time.Second
	if d.s.opt.Plain {
		every = 10 * time.Second
	}
	t := time.NewTicker(every)
	defer t.Stop()
	for {
		select {
		case <-d.quit:
			d.erase()
			return
		case <-t.C:
			d.s.pollDisks()
			d.draw()
		}
	}
}

func (d *display) stop() {
	select {
	case <-d.quit:
	default:
		close(d.quit)
	}
	<-d.done
}

func (d *display) erase() {
	w := d.s.opt.Term
	if d.s.opt.Plain || d.lines == 0 {
		return
	}
	fmt.Fprintf(w, "\x1b[%dA", d.lines)
	for i := 0; i < d.lines; i++ {
		fmt.Fprint(w, "\x1b[2K\n")
	}
	fmt.Fprintf(w, "\x1b[%dA", d.lines)
	d.lines = 0
}

func (d *display) draw() {
	s := d.s
	w := s.opt.Term
	ls := s.statusLines()
	if s.opt.Plain {
		fmt.Fprintln(w, strings.Join(ls, "; "))
		return
	}
	if d.lines > 0 {
		fmt.Fprintf(w, "\x1b[%dA", d.lines)
	}
	for _, l := range ls {
		fmt.Fprintf(w, "\x1b[2K%s\n", s.bold(l))
	}
	for i := len(ls); i < d.lines; i++ {
		fmt.Fprint(w, "\x1b[2K\n")
	}
	if d.lines > len(ls) {
		fmt.Fprintf(w, "\x1b[%dA", d.lines-len(ls))
	}
	d.lines = len(ls)
}

func (s *Scan) bold(l string) string {
	if !s.opt.Color {
		return l
	}
	if i := strings.IndexByte(l, ':'); i > 0 {
		return "\x1b[1m" + l[:i] + "\x1b[0m" + l[i:]
	}
	return l
}

// pollDisks puts a disk whose own error counters moved in the problem state
// (5.7.2).
func (s *Scan) pollDisks() {
	for _, g := range s.groups {
		if g.src == nil || !g.haveFirst {
			continue
		}
		if st, err := g.src.Stats(); err == nil {
			if e := (st.ReadErrors - g.devFirst.ReadErrors) + (st.ReadRetries - g.devFirst.ReadRetries); e > 0 {
				g.trouble(fmt.Sprintf("%s counted %d errors and retries", g.name, e))
			}
		}
	}
}

func profileWord(g *group) string {
	if g.hdd {
		return "hdd"
	}
	return "ssd"
}

// statusLines is the block: each disk group, then the whole scan.
func (s *Scan) statusLines() []string {
	now := time.Now()
	var ls []string
	for _, g := range s.groups {
		found := "found"
		if !g.walked.Load() {
			found = "found so far"
		}
		l := fmt.Sprintf("disk %d (%s, %s): %s of %s files, %s of %s read (%s)", g.n, profileWord(g), g.name,
			ui.Count(g.filesRead.Load()), ui.Count(g.filesFound.Load()), ui.Bytes(g.bytesRead.Load()), ui.Bytes(g.bytesFound.Load()), found)
		if r, ok := g.meter.Rate(now); ok {
			l += ", " + ui.Rate(r)
		}
		if g.d != nil {
			st := g.d.Stats(now)
			l += fmt.Sprintf("; W %d R %d Q %d", st.Tuner.Readers, st.SlowLane, st.Queue)
			if st.Quarantined > 0 {
				l += fmt.Sprintf("; %s regions slow", ui.Count(int64(st.Quarantined)))
			}
			l += "; hold " + ui.Bytes(s.held.Load())
		} else {
			l += fmt.Sprintf("; stalls %s, deferred %s", ui.Count(g.stalls.Load()), ui.Count(g.deferred.Load()))
			if g.sweeping.Load() && s.opt.Mode == Full {
				// The walk is done, so the total is known: the index's
				// estimate against the budget (5.13.9), from about 74,800
				// bytes a chunk down to every chunk at the minimum.
				b := g.bytesFound.Load()
				l += fmt.Sprintf("; index estimate %s-%s for %s; budget %s",
					ui.Bytes(b/74_800*48), ui.Bytes(b/16_384*48), ui.Bytes(b), ui.Bytes(s.budget))
			}
		}
		if p := g.problemNow(); p != "" {
			l += "; problem: " + p
		}
		ls = append(ls, l)
	}
	all := fmt.Sprintf("%s: %s files done", s.verb, ui.Count(s.c.applied.Load()))
	if s.idx != nil {
		all += fmt.Sprintf(", %s chunks (%s distinct)", ui.Count(s.c.chunks.Load()), ui.Count(s.idx.distinct.Load()))
	}
	all += fmt.Sprintf("; memory %s of %s", ui.Bytes(s.memNow()+s.held.Load()), ui.Bytes(s.budget))
	if r := s.stopped(); r != "" {
		all += "; stopping"
	}
	return append(ls, all)
}

// say writes a line on the terminal.
func (s *Scan) say(format string, a ...interface{}) {
	if s.opt.Term != nil {
		fmt.Fprintf(s.opt.Term, format+"\n", a...)
	}
}

// pct is part of whole as a whole percentage.
func pct(part, whole int64) string {
	if whole <= 0 {
		return "0%"
	}
	return fmt.Sprintf("%d%%", part*100/whole)
}

// table writes one of the two tables (5.17.5-6): files, total size, wasted
// by whole copies, wasted by shared chunks.
func (s *Scan) table(w io.Writer, title string, rows []row, cap int) {
	full := s.opt.Mode == Full
	fmt.Fprintf(w, "%-16s %13s %10s %14s %14s\n", title, "files", "total", "wasted:copies", "wasted:chunks")
	shown := rows
	var rest *row
	if cap > 0 && len(rows) > cap {
		shown = rows[:cap]
		rest = &row{name: "(all others)"}
		for _, r := range rows[cap:] {
			rest.files += r.files
			rest.bytes += r.bytes
			rest.wastedFiles += r.wastedFiles
			rest.wastedChunks += r.wastedChunks
		}
	}
	line := func(r row) {
		chunks := "not measured"
		if full {
			chunks = ui.Bytes(r.wastedChunks)
		}
		fmt.Fprintf(w, "  %-14s %13s %10s %14s %14s\n", r.name, ui.Count(r.files), ui.Bytes(r.bytes), ui.Bytes(r.wastedFiles), chunks)
	}
	for _, r := range shown {
		line(r)
	}
	if rest != nil {
		line(*rest)
		if s.duplog != nil {
			fmt.Fprintf(w, "  (the dup log's footer has all %s rows)\n", ui.Count(int64(len(rows))))
		}
	}
}

// summary is the end of a scan on the terminal (5.17.4). It lists no file:
// the only paths in it are the ROOTs', the outputs' and the record-removal
// command's, each quoted (5.17.8).
func (s *Scan) summary(rep *report) {
	w := s.opt.Term
	if w == nil {
		return
	}
	q := ui.ShellQuote
	t := rep.totals
	found := s.c.inodes.Load()
	foundWord := "found"
	if !rep.walked {
		foundWord = "found so far"
	}
	if !rep.complete {
		what := "stopped (Ctrl-C)"
		if rep.stoppedBy == "memory" {
			what = "stopped at the memory budget"
		}
		log := "no dup log asked for"
		if s.duplog != nil {
			log = "partial dup log written"
		}
		s.say("%s: %s; counts cover the %s files read of %s %s", what, log, ui.Count(t.Inodes), ui.Count(found), foundWord)
	}
	if rep.stoppedBy == "memory" {
		s.say("stopped: the memory budget was reached (budget %s: index %s, file table %s, hold %s) after %s files and %s read, of %s files and %s %s (%s of the bytes); rerun with a larger --buffer, or scan fewer roots at once",
			ui.Bytes(s.budget), ui.Bytes(s.indexBytes()), ui.Bytes(s.memNow()-s.indexBytes()), ui.Bytes(s.hold),
			ui.Count(s.c.filesRead.Load()), ui.Bytes(s.c.bytesRead.Load()), ui.Count(found), ui.Bytes(s.c.bytesFound.Load()), foundWord, pct(s.c.bytesRead.Load(), s.c.bytesFound.Load()))
	}
	mode := "full"
	if s.opt.Mode == FilesOnly {
		s.say("files only: chunk-level sharing was NOT measured (no chunk counts, no RevFS prediction); run a full scan once per drive")
		mode = "files-only"
	}
	together := "read together"
	if len(s.groups) == 1 {
		together = "one disk"
	}
	s.say("scan: %s, %s on %s, %s", mode, plural(len(s.roots), "root"), plural(len(s.groups), "disk"), together)
	for _, r := range s.roots {
		g := r.group
		how := "from the disk"
		if g.how == "flag" {
			how = "set by --medium-src"
		}
		s.say("root %d %s: %s, %s; disk %d (%s)", r.n, q(r.abs), profileWord(g), how, g.n, g.name)
	}
	s.say("%s, %s, %s (not followed), %s (not opened); %s not entered%s; %s not read",
		plural(int(found), "file"), plural(int(s.c.dirs.Load()), "folder"), plural(int(s.c.links.Load()), "symlink"),
		plural(int(s.c.fifos.Load()+s.c.sockets.Load()+s.c.devices.Load()+s.c.others.Load()), "other entry"),
		plural(int(s.c.mountsNotEntered.Load()+s.c.mountsNoAtime.Load()), "mount point"), noatimeNote(s.c.mountsNoAtime.Load()),
		plural(int(s.c.dataless.Load()), "dataless file"))
	took := s.readEnd.Sub(s.started)
	avg := ""
	if took > 0 {
		avg = ", " + ui.Rate(float64(s.c.bytesRead.Load())/took.Seconds())
	}
	bound := "disk-bound"
	if s.cpuBoundNow() {
		bound = "CPU-bound"
	}
	s.say("%s read in %s%s, %s", ui.Bytes(s.c.bytesRead.Load()), ui.Clock(took), avg, bound)
	if s.opt.Mode == FilesOnly {
		s.say("  %s skipped as unique sizes (not read)", ui.Bytes(t.BytesSkipped))
	}
	var at []string
	for _, r := range s.roots {
		switch r.atime {
		case "noatime":
			at = append(at, fmt.Sprintf("root %d kept (mounted noatime)", r.n))
		case "read-only":
			at = append(at, fmt.Sprintf("root %d kept (mounted read-only)", r.n))
		default:
			at = append(at, fmt.Sprintf("root %d may be updated by the reads (mounted without noatime; --ignore-noatime)", r.n))
		}
	}
	s.say("access times: %s", strings.Join(at, "; "))
	s.say("whole files: %s, %s; %s; %s with copies; %s; %s wasted",
		plural(int(t.Paths), "path"), plural(int(t.Inodes), "file"), plural(int(t.Contents), "content"), ui.Count(t.Groups),
		plural(int(t.ExtraCopies), "extra copy"), ui.Bytes(t.WastedFiles))
	s.say("  empty files: %s (one group, wasting nothing)", plural(int(t.EmptyPaths), "path"))
	s.say("  hard links: %s (no space)", plural(int(t.LinkPaths), "extra path"))
	clone := fmt.Sprintf("  clones: %s whole (%s saved), %s edited or partial (%s saved)", ui.Count(t.Clones), ui.Bytes(t.CloneBytesWhole), ui.Count(t.EditedClones), ui.Bytes(t.CloneBytesEdited))
	if t.CloneUnknown > 0 {
		clone += fmt.Sprintf("; clone status unknown: %s files, %s counted as wasted", ui.Count(t.CloneUnknown), ui.Bytes(rep.cloneUnkB))
	}
	var skipped []string
	for _, r := range s.roots {
		switch r.cloneCheck {
		case "skipped":
			skipped = append(skipped, fmt.Sprintf("skipped on root %d (%s can't clone)", r.n, fsName(r.vol.Type)))
		case "not-run":
			skipped = append(skipped, fmt.Sprintf("not run on root %d (the scan was stopped)", r.n))
		}
	}
	if len(skipped) > 0 {
		clone += "; clone check " + strings.Join(skipped, ", ")
	} else {
		clone += "; clone check done"
	}
	s.say("%s", clone)
	if ct := rep.chunks; ct != nil {
		ratio := 0.0
		if ct.DistinctBytes > 0 {
			ratio = float64(ct.Bytes) / float64(ct.DistinctBytes)
		}
		avgChunk := int64(0)
		if ct.Chunks > 0 {
			avgChunk = ct.Bytes / ct.Chunks
		}
		s.say("chunks: %s (%s distinct); %s, %s distinct; ratio %.2f; %s wasted, %s of it only chunks catch; avg %s",
			ui.Count(ct.Chunks), ui.Count(ct.Distinct), ui.Bytes(ct.Bytes), ui.Bytes(ct.DistinctBytes), ratio,
			ui.Bytes(ct.WastedChunks), ui.Bytes(max(0, ct.WastedChunks-t.WastedFiles)), ui.Bytes(avgChunk))
		s.say("revfs would store: %s objects, %s + %s frames; %s on disk at 4 KiB a block (an assumption: the store's volume isn't known); manifests, the metadata database and the ledger not included",
			ui.Count(ct.RevfsObjects), ui.Bytes(ct.DistinctBytes), ui.Bytes(ct.RevfsObjectBytes-ct.DistinctBytes), ui.Bytes(ct.RevfsOnDisk4K))
	}
	s.table(w, "by extension", rep.ext, 25)
	s.table(w, "by size", rep.size, 0)
	s.recordsLines()
	if len(rep.top) > 0 {
		var top []string
		for i, c := range rep.top {
			top = append(top, fmt.Sprintf("#%d %s x %d copies, %s wasted", i+1, ui.Bytes(c.size), c.paths, ui.Bytes(c.wasted)))
		}
		s.say("largest waste by whole copies: %s", strings.Join(top, "; "))
	}
	for _, g := range s.groups {
		if g.hdd {
			s.say("disk %d (hdd): %s stalls, %s files deferred, %s files in more than one extent", g.n, ui.Count(g.stalls.Load()), ui.Count(g.deferred.Load()), ui.Count(g.fragmented.Load()))
		} else if g.d != nil {
			st := g.d.Stats(time.Now())
			l := fmt.Sprintf("disk %d (ssd): %s regions slow, %s probes (%s fresh); W %d, R %d, Q %d (%s); hold %s, peak %s; open-files cap %s",
				g.n, ui.Count(int64(st.Quarantined)), ui.Count(st.Probed), ui.Count(st.ProbedFresh), st.Tuner.Readers, st.SlowLane, st.Queue, st.QueueHow,
				ui.Bytes(s.hold), ui.Bytes(s.holdPeak.Load()), ui.Count(int64(g.openCap)))
			if g.capWhy != "" {
				l += " (" + g.capWhy + ")"
			}
			l += fmt.Sprintf("; %s times a read waited for room in the hold", ui.Count(st.Ineligible))
			s.say("%s", l)
		}
		if p := g.problemNow(); p != "" {
			s.say("disk %d has a problem: %s", g.n, p)
		}
	}
	s.say("memory: budget %s (the SSD hold %s of it), peak %s held", ui.Bytes(s.budget), ui.Bytes(s.hold), ui.Bytes(s.memPeak.Load()+s.holdPeak.Load()))
	if n := s.errs.Count(); n > 0 {
		s.say("%s: see %s", plural(int(n), "error"), q(s.errPath))
	} else if s.errs.Written() {
		s.say("errors: none (notes in %s)", q(s.errPath))
	} else {
		s.say("errors: none")
	}
	if s.duplog != nil {
		s.say("dup log: %s", q(s.duplog.path))
	}
}

func (s *Scan) indexBytes() int64 {
	var n int64
	if s.idx != nil {
		n += s.idx.bytes.Load()
	}
	for _, x := range s.studyIdx {
		n += x.bytes.Load()
	}
	return n
}

func noatimeNote(n int64) string {
	if n == 0 {
		return ""
	}
	return fmt.Sprintf(" (%s of them not noatime)", ui.Count(n))
}

func plural(n int, word string) string {
	if n == 1 {
		return "1 " + word
	}
	switch {
	case strings.HasSuffix(word, "copy"), strings.HasSuffix(word, "entry"):
		return ui.Count(int64(n)) + " " + word[:len(word)-1] + "ies"
	}
	return ui.Count(int64(n)) + " " + word + "s"
}

// kinds is "1,204 files, 3 folders and 2 links" (the kinds that aren't 0).
func kinds(files, dirs, links int64) string {
	var parts []string
	for _, k := range []struct {
		n    int64
		word string
	}{{files, "file"}, {dirs, "folder"}, {links, "link"}} {
		if k.n > 0 {
			parts = append(parts, plural(int(k.n), k.word))
		}
	}
	switch len(parts) {
	case 0:
		return "none"
	case 1:
		return parts[0]
	}
	return strings.Join(parts[:len(parts)-1], ", ") + " and " + parts[len(parts)-1]
}

// recordsLines is the record count, and when it isn't 0, the command that
// removes them, naming the real scanned folders (5.14.3, Q's decision A).
func (s *Scan) recordsLines() {
	total := s.c.recordFiles.Load() + s.c.recordDirs.Load() + s.c.recordLinks.Load()
	if total == 0 {
		s.say("records: none")
		return
	}
	if len(s.roots) == 1 {
		s.say("records: %s carry user.qrux.revfs.* attributes (left as they were)", kinds(s.c.recordFiles.Load(), s.c.recordDirs.Load(), s.c.recordLinks.Load()))
	} else {
		var parts []string
		for _, r := range s.roots {
			if r.records.Load() > 0 {
				parts = append(parts, fmt.Sprintf("root %d: %s", r.n, kinds(r.recFiles.Load(), r.recDirs.Load(), r.recLinks.Load())))
			}
		}
		s.say("records: %s (left as they were)", strings.Join(parts, "; "))
	}
	var args []string
	cross := false
	for _, r := range s.roots {
		if r.records.Load() == 0 {
			continue
		}
		if r.vol.ReadOnly {
			s.say("  root %d's volume is mounted read-only; remount it read-write to remove them", r.n)
			continue
		}
		args = append(args, ui.ShellQuote(r.abs))
		cross = cross || r.crossed.Load()
	}
	if len(args) == 0 {
		return
	}
	cmd := "qclone --remove-revfs-xattrs --apply"
	if cross {
		cmd += " --cross-mounts"
	}
	s.say("  to remove them:  %s %s", cmd, strings.Join(args, " "))
	s.say("  (without --apply it only counts)")
}
