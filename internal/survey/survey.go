// Package survey measures how a volume's files sit on its disk, reading
// metadata only (spec v6.2 5.2): how many extents each file has, the gaps
// between extents in disk order, and how far the copy's order S is from disk
// order. It writes nothing, reads no file's data, and reports numbers only,
// never a name. qfrag uses it too.
package survey

import (
	"context"
	"errors"
	"fmt"
	"io/fs"
	"math"
	"sort"
	"time"

	"qclone/internal/extent"
	"qclone/internal/plan"
)

// Report is what a survey found.
type Report struct {
	Layout   plan.Layout
	Walk     time.Duration // the walk and the extent lookups
	Files    int64
	Bytes    int64
	Empty    int64 // files with no bytes
	Unmapped int64 // files the file system wouldn't map
	Errors   int64 // files or folders that couldn't be read
	Dirs     int64

	PerFile []Bucket // files by their number of extents
	Gaps    []Bucket // gaps between neighboring extents, in disk order

	// Reading every file in S order, extent by extent, against one sweep
	// in disk order.
	SSeeks, SBackward, SLong int64 // jumps, of which backward, and of which longer than LongSeek
	SDistance                int64 // bytes the head travels between extents
	DiskSeeks, DiskLong      int64
	DiskDistance             int64
	Extents                  int64
}

// LongSeek is where reading through a gap stops paying and a seek is
// cheaper: about 150 MB/s for 12 ms (spec 5.5.3, Claude's estimate).
const LongSeek = 2 << 20

// Bucket is a histogram bar: values up to Max (inclusive), Count of them.
type Bucket struct {
	Label string
	Max   int64
	Count int64
}

func perFileBuckets() []Bucket {
	return []Bucket{{"1", 1, 0}, {"2", 2, 0}, {"3-4", 4, 0}, {"5-8", 8, 0}, {"9-16", 16, 0}, {"17-64", 64, 0}, {"65-1k", 1024, 0}, {"over 1k", math.MaxInt64, 0}}
}

func gapBuckets() []Bucket {
	return []Bucket{{"none (touching)", 0, 0}, {"under 64 KiB", 64<<10 - 1, 0}, {"64 KiB-1 MiB", 1<<20 - 1, 0}, {"1-2 MiB", 2<<20 - 1, 0}, {"2-16 MiB", 16<<20 - 1, 0}, {"16-256 MiB", 256<<20 - 1, 0}, {"256 MiB-4 GiB", 4<<30 - 1, 0}, {"4 GiB and up", math.MaxInt64, 0}}
}

func count(bs []Bucket, v int64) {
	for i := range bs {
		if v <= bs[i].Max {
			bs[i].Count++
			return
		}
	}
}

// Run surveys everything under root, in the order layout gives. progress,
// if set, is called now and then with the files done.
func Run(ctx context.Context, root string, layout plan.Layout, progress func(files int64)) (*Report, error) {
	r := &Report{Layout: layout, PerFile: perFileBuckets(), Gaps: gapBuckets()}
	p := &plan.Plan{Roots: []plan.Root{{Arg: root, Src: root, Dst: root, Contents: true, Kind: plan.Dir}}, Dst: root}
	t0 := time.Now()
	var inS []extent.Extent // every extent, files in S order, each file's in file order
	last := time.Now()
	err := plan.Walk(ctx, p, layout.Sort(), func(en plan.Entry) bool {
		if en.Err != nil {
			r.Errors++
			return false
		}
		m := en.Info.Mode()
		switch {
		case m.IsDir():
			r.Dirs++
		case m.IsRegular():
			r.Files++
			size := en.Info.Size()
			r.Bytes += size
			if size == 0 {
				r.Empty++
				break
			}
			es, err := extent.Path(en.Src, size)
			switch {
			case errors.Is(err, extent.ErrNoMap):
				r.Unmapped++
			case err != nil:
				r.Errors++
			case len(es) == 0:
				r.Unmapped++
			default:
				count(r.PerFile, int64(len(es)))
				inS = append(inS, es...)
			}
		}
		if progress != nil && time.Since(last) > 10*time.Second {
			last = time.Now()
			progress(r.Files)
		}
		return m.IsDir() || m&fs.ModeSymlink == 0
	})
	if err != nil {
		return nil, err
	}
	r.Walk = time.Since(t0)
	r.Extents = int64(len(inS))
	for i := 1; i < len(inS); i++ {
		jump := inS[i].Physical - inS[i-1].End()
		if jump == 0 {
			continue
		}
		r.SSeeks++
		if jump < 0 {
			r.SBackward++
			jump = -jump
		}
		if jump > LongSeek {
			r.SLong++
		}
		r.SDistance += jump
	}
	disk := append([]extent.Extent(nil), inS...)
	sort.Slice(disk, func(i, j int) bool { return disk[i].Physical < disk[j].Physical })
	for i := 1; i < len(disk); i++ {
		gap := max(disk[i].Physical-disk[i-1].End(), 0) // overlap: shared blocks (clones)
		count(r.Gaps, gap)
		if gap > 0 {
			r.DiskSeeks++
			r.DiskDistance += gap
		}
		if gap > LongSeek {
			r.DiskLong++
		}
	}
	return r, nil
}

// Lines is the report, for the terminal: numbers, never names.
func (r *Report) Lines() []string {
	pct := func(n, of int64) string {
		if of == 0 {
			return "-"
		}
		return fmt.Sprintf("%.1f%%", 100*float64(n)/float64(of))
	}
	gb := func(b int64) string { return fmt.Sprintf("%.1f GB", float64(b)/1e9) }
	mapped := r.Files - r.Empty - r.Unmapped
	out := []string{
		fmt.Sprintf("survey: %d files (%s) in %d folders, walked and mapped in %s; S is the %s layout", r.Files, gb(r.Bytes), r.Dirs, r.Walk.Round(time.Millisecond), r.Layout),
		fmt.Sprintf("survey: %d mapped, %d empty, %d the file system wouldn't map, %d unreadable", mapped, r.Empty, r.Unmapped, r.Errors),
		"survey: extents per file",
	}
	for _, b := range r.PerFile {
		out = append(out, fmt.Sprintf("  %-8s %10d  %6s", b.Label, b.Count, pct(b.Count, mapped)))
	}
	if mapped > 0 {
		out = append(out, fmt.Sprintf("  average %.2f extents a file", float64(r.Extents)/float64(mapped)))
	}
	out = append(out, "survey: gaps between neighboring extents, in disk order")
	for _, b := range r.Gaps {
		out = append(out, fmt.Sprintf("  %-16s %10d  %6s", b.Label, b.Count, pct(b.Count, max(r.Extents-1, 0))))
	}
	out = append(out,
		"survey: reading every file in S order, against one sweep in disk order",
		fmt.Sprintf("  S order:    %10d jumps (%d backward, %d over 2 MiB), the head travels %s", r.SSeeks, r.SBackward, r.SLong, gb(r.SDistance)),
		fmt.Sprintf("  disk order: %10d jumps (%d over 2 MiB), the head travels %s", r.DiskSeeks, r.DiskLong, gb(r.DiskDistance)),
	)
	if r.DiskDistance > 0 {
		out = append(out, fmt.Sprintf("  S order moves the head %.1f times as far", float64(r.SDistance)/float64(r.DiskDistance)))
	}
	// An estimate, with its assumptions in the line: 12 ms a long jump,
	// 150 MB/s streaming.
	est := func(long int64) time.Duration {
		return time.Duration(float64(r.Bytes)/150e6*float64(time.Second)) + time.Duration(long)*12*time.Millisecond
	}
	out = append(out, fmt.Sprintf("  estimate at 150 MB/s and 12 ms per jump over 2 MiB: S order %s, disk order %s", est(r.SLong).Round(time.Second), est(r.DiskLong).Round(time.Second)))
	return out
}
