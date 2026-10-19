package scan

import (
	"fmt"
	"math"
	"strings"
	"sync"
	"syscall"
	"time"

	"qclone/internal/cdc"
)

// studyCount is one candidate's numbers (5.21.5).
type studyCount struct {
	mu            sync.Mutex
	chunks, bytes int64
	sum, sumSq    float64 // over chunks cut by the test or at MAX, for the deviation
	cutN          int64
	lengths       [6]int64 // tail, 16K-32K, 32K-64K, 64K-128K, 128K-256K, 256K
}

// studyWhole is the data set's whole-file distinct bytes: each distinct
// content once, by spread-nc2's content id.
type studyWhole struct {
	mu       sync.Mutex
	seen     map[[24]byte]bool
	distinct int64
	files    int64
	bytes    int64
	sizes    [8]int64
}

func (s *Scan) initStudy() {
	for range cdc.Candidates {
		s.studyIdx = append(s.studyIdx, newIndex())
		s.study = append(s.study, &studyCount{})
	}
	s.whole = &studyWhole{seen: map[[24]byte]bool{}}
}

// studyFile counts one file for every candidate.
func (s *Scan) studyFile(f *fileRec, st *stream) {
	for k, ct := range st.cuts {
		c := s.study[k]
		x := s.studyIdx[k]
		var lens [6]int64
		var sum, sumSq float64
		var cutN int64
		for _, ck := range ct.chunks {
			var name [16]byte
			copy(name[:], ck.name[:16])
			x.add(&name, ck.n)
			n := int64(ck.n)
			switch ck.how {
			case cdc.ByEnd:
				lens[0]++
				continue
			case cdc.ByMax:
				lens[5]++
			default:
				switch {
				case n < 32<<10:
					lens[1]++
				case n < 64<<10:
					lens[2]++
				case n < 128<<10:
					lens[3]++
				default:
					lens[4]++
				}
			}
			cutN++
			sum += float64(n)
			sumSq += float64(n) * float64(n)
		}
		c.mu.Lock()
		c.chunks += int64(len(ct.chunks))
		c.bytes += f.m.size
		for i := range lens {
			c.lengths[i] += lens[i]
		}
		c.sum += sum
		c.sumSq += sumSq
		c.cutN += cutN
		c.mu.Unlock()
	}
	id := contentID(f.m.size, st.cuts[0].chunks)
	var key [24]byte
	copy(key[:16], id[:])
	for i := 0; i < 8; i++ {
		key[16+i] = byte(f.m.size >> (8 * i))
	}
	w := s.whole
	w.mu.Lock()
	if !w.seen[key] {
		w.seen[key] = true
		w.distinct += f.m.size
	}
	w.files++
	w.bytes += f.m.size
	w.sizes[bucketOf(f.m.size)]++
	w.mu.Unlock()
}

// studyEmpty counts an empty file (it has no chunks, and isn't read).
func (s *Scan) studyEmpty() {
	w := s.whole
	w.mu.Lock()
	w.files++
	w.sizes[0]++
	w.mu.Unlock()
}

// StudyNumbers is one candidate's result.
type StudyNumbers struct {
	Name                            string
	MaskS, MaskL                    uint64
	Chunks, Distinct, DistinctBytes int64
	DupBytes, ObjectBytes, Mean, SD int64
	Lengths                         [6]int64
}

func (s *Scan) studyNumbers() []StudyNumbers {
	var out []StudyNumbers
	for k, c := range cdc.Candidates {
		sc := s.study[k]
		x := s.studyIdx[k]
		var distinct, distinctBytes int64
		x.each(func(e *entry) {
			distinct++
			distinctBytes += int64(e.n)
		})
		n := StudyNumbers{Name: c.Name, MaskS: c.MaskS, MaskL: c.MaskL, Chunks: sc.chunks, Distinct: distinct,
			DistinctBytes: distinctBytes, DupBytes: sc.bytes - distinctBytes, ObjectBytes: distinctBytes + frameOverhead*distinct, Lengths: sc.lengths}
		if sc.chunks > 0 {
			n.Mean = int64(math.Round(float64(sc.bytes) / float64(sc.chunks)))
		}
		if sc.cutN > 0 {
			m := sc.sum / float64(sc.cutN)
			n.SD = int64(math.Round(math.Sqrt(math.Max(0, sc.sumSq/float64(sc.cutN)-m*m))))
		}
		out = append(out, n)
	}
	return out
}

// Winner applies the rule that picks the masks (5.21.8) to object bytes per
// data set (objects[d][c], candidates in cdc.Candidates' order, the default
// first) and each data set's bytes: the candidate with the smallest mean of
// its object bytes over the default's, ties to the earlier one; the default
// changes only if that one is no worse than the default on every data set
// and saves at least 0.1% of all the bytes in all. It returns the winner's
// index (0: the default stays).
func Winner(objects [][]int64, bytes []int64) int {
	if len(objects) == 0 {
		return 0
	}
	best, bestMean := 0, math.Inf(1)
	for c := range objects[0] {
		var m float64
		for d := range objects {
			m += float64(objects[d][c]) / float64(max(objects[d][0], 1))
		}
		m /= float64(len(objects))
		if m < bestMean {
			best, bestMean = c, m
		}
	}
	if best == 0 {
		return 0
	}
	var saved, total int64
	for d := range objects {
		if objects[d][best] > objects[d][0] {
			return 0 // worse on some data set
		}
		saved += objects[d][0] - objects[d][best]
		total += bytes[d]
	}
	if float64(saved) < 0.001*float64(total) {
		return 0
	}
	return best
}

// studyBlock is the study's report (5.21.7): ASCII, one record per line,
// numbers only: no path, no name, no extension, no volume, no mount point,
// no time of day, no device name, no hash.
func (s *Scan) studyBlock(seconds int64) []string {
	status := "complete"
	switch s.stopped() {
	case "interrupt":
		status = "partial interrupted"
	case "memory":
		status = "partial memory"
	}
	w := s.whole
	l := []string{
		"--- qclone mask study 2 ---",
		"version " + s.opt.Version,
		"status " + status,
		fmt.Sprintf("chunker fastcdc min %d normal %d max %d gear revfs-splitmix64", cdc.Min, cdc.Normal, cdc.Max),
		fmt.Sprintf("roots %d", len(s.roots)),
	}
	for _, r := range s.roots {
		prof := "ssd"
		if r.group.hdd {
			prof = "hdd"
		}
		l = append(l, fmt.Sprintf("root %d fs %s profile %s atime %s", r.n, numbersOnlyFS(r.vol.Type), prof, r.atime))
	}
	l = append(l,
		fmt.Sprintf("files %d", w.files),
		fmt.Sprintf("bytes %d", w.bytes),
		fmt.Sprintf("not_read dataless %d unreadable %d changed %d", s.c.dataless.Load(), s.c.unreadable.Load(), s.c.changed.Load()),
	)
	var sizes []string
	for i, n := range bucketNames {
		sizes = append(sizes, fmt.Sprintf("%s %d", n, w.sizes[i]))
	}
	l = append(l, "sizes "+strings.Join(sizes, " "), fmt.Sprintf("wholefile distinct_bytes %d", w.distinct))
	nums := s.studyNumbers()
	for _, n := range nums {
		l = append(l,
			fmt.Sprintf("candidate %s mask_s 0x%016x mask_l 0x%016x chunks %d distinct %d distinct_bytes %d dup_bytes %d object_bytes %d mean %d sd %d",
				n.Name, n.MaskS, n.MaskL, n.Chunks, n.Distinct, n.DistinctBytes, n.DupBytes, n.ObjectBytes, n.Mean, n.SD),
			fmt.Sprintf("lengths %s tail %d 16K-32K %d 32K-64K %d 64K-128K %d 128K-256K %d 256K %d",
				n.Name, n.Lengths[0], n.Lengths[1], n.Lengths[2], n.Lengths[3], n.Lengths[4], n.Lengths[5]))
	}
	order := make([]int, len(nums))
	for i := range order {
		order[i] = i
	}
	for i := 1; i < len(order); i++ { // stable: ties keep the candidates' order
		for k := i; k > 0 && nums[order[k]].ObjectBytes < nums[order[k-1]].ObjectBytes; k-- {
			order[k], order[k-1] = order[k-1], order[k]
		}
	}
	for rank, i := range order {
		l = append(l, fmt.Sprintf("rank %d %s object_bytes %d vs_default %d", rank+1, nums[i].Name, nums[i].ObjectBytes, nums[i].ObjectBytes-nums[0].ObjectBytes))
	}
	verdict := "none partial"
	if status == "complete" {
		objs := make([]int64, len(nums))
		for i, n := range nums {
			objs[i] = n.ObjectBytes
		}
		if wi := Winner([][]int64{objs}, []int64{w.bytes}); wi == 0 {
			verdict = "default stays"
		} else {
			verdict = "switch to " + nums[wi].Name
		}
	}
	bound := "disk"
	if s.cpuBoundNow() {
		bound = "cpu"
	}
	l = append(l, "verdict "+verdict, fmt.Sprintf("time seconds %d bound %s", seconds, bound))
	l = append(l, fmt.Sprintf("--- end %d lines ---", len(l)+1))
	return l
}

// numbersOnlyFS is plan.FSType's name, or unknown: a short lowercase word,
// never anything that names a volume.
func numbersOnlyFS(t string) string {
	if t == "" {
		return "unknown"
	}
	for _, c := range t {
		if !(c >= 'a' && c <= 'z' || c >= '0' && c <= '9') {
			return "unknown"
		}
	}
	return t
}

// cpuBoundNow: the process used most of every core while it read (5.8.8):
// the chunkers and BLAKE3 couldn't keep up with the disks.
func (s *Scan) cpuBoundNow() bool {
	var ru syscall.Rusage
	if syscall.Getrusage(syscall.RUSAGE_SELF, &ru) != nil {
		return false
	}
	cpu := time.Duration(ru.Utime.Nano() + ru.Stime.Nano())
	wall := time.Since(s.started)
	return wall > 0 && float64(cpu) > 0.8*float64(wall)*float64(numCPU())
}
