package ui

// v6's lines (spec v6.2 5.15): the phase of a spinning source, the reorder
// buffer, the signing key, a red line for hash mismatches, and a disk's
// problem state. ASCII, like the rest.

import (
	"fmt"
	"path/filepath"
	"time"

	"qclone/internal/copier"
)

// spinner replaces READS, FLYING and SLOW when the source is spinning: none
// of v5's lanes run there.
func (r *renderer) spinner() []*line {
	s := r.s
	l := r.nl().add(bcyan, " PHASE  ").add(bold, s.Phase)
	if s.SkippedRanges == 0 {
		l.add(gray, "   nothing skipped")
	} else {
		l.add(plain, "   "+plural(int(s.SkippedRanges), "range")+" skipped, "+Bytes(s.SkippedBytes))
	}
	switch s.Phase {
	case "sweep":
		l.add(plain, "   skip "+Bytes(s.SkipSize))
		if s.Sweeps > 1 {
			l.add(gray, fmt.Sprintf("   sweep %d", s.Sweeps))
		}
	case "gentle return":
		l.add(plain, "   got back "+Bytes(s.Returned))
	case "grind":
		l.add(plain, "   got back "+Bytes(s.Returned)+", ground "+Bytes(s.Ground))
	}
	return []*line{l}
}

// v6 lines after the readers: buffer, signing, mismatches, problems.
func (r *renderer) v6() []*line {
	s := r.s
	var out []*line
	if s.Ordered {
		l := r.nl().add(bcyan, " BUFFER ")
		ram := s.BufferHeld - s.ScratchHeld
		l.add(plain, "RAM "+Bytes(ram)+" of "+Bytes(s.BufferRAM))
		if s.ScratchCap > 0 {
			l.add(plain, "   scratch "+Bytes(s.ScratchHeld)+" of "+Bytes(s.ScratchCap))
		}
		if s.Units > 1 {
			l.add(plain, fmt.Sprintf("   unit %s of %s", Count(s.UnitsIn), Count(s.Units)))
			if s.UnitNow != "" {
				l.add(plain, ": ").add(bold, TruncLeft(Clean(s.UnitNow), max(r.W-l.w-4, 8)))
			}
		}
		l.add(gray, fmt.Sprintf("   %s layout, %s", s.Layout, batches(s.Batches)))
		if s.WriterWaiting && !s.Done {
			l.add(gray, ", writer waiting for reads")
		}
		out = append(out, l)
	}
	if s.Signing {
		l := r.nl().add(bcyan, " SIGN   ").add(plain, "Secure Enclave  "+Count(s.Signed)+" signed")
		if s.SignTime > 0 && s.Signed > 0 {
			l.add(plain, fmt.Sprintf(", %.0f a second", float64(s.Signed)/s.SignTime.Seconds()))
		}
		if s.SigReused > 0 {
			l.add(gray, ", "+Count(s.SigReused)+" reused from the source")
		}
		if s.SignFailed > 0 {
			l.add(bred, ", "+Count(s.SignFailed)+" failed (unsigned)")
		}
		out = append(out, l)
	}
	if s.Mismatches > 0 {
		l := r.nl().add(bred, " MISMATCH ").add(red, Count(s.Mismatches)+" source "+noun(int(s.Mismatches), "file")+" don't match their hashes: see ")
		l.add(bred, TruncLeft(Clean(filepath.Base(s.MismatchFile)), max(r.W-l.w, 8)))
		out = append(out, l)
	}
	if s.DstProblem != "" {
		out = append(out, r.nl().add(bred, " PROBLEM ").add(red, TruncRight("destination: "+Clean(s.DstProblem)+"; stopped: qclone doesn't write to a disk with a problem", max(r.W-9, 8))))
	} else if s.SrcProblem != "" {
		out = append(out, r.nl().add(byellow, " PROBLEM ").add(yellow, TruncRight("source: "+Clean(s.SrcProblem)+"; nothing is written to it", max(r.W-9, 8))))
	}
	return out
}

// summaryV6 is the end-of-run lines v6 adds. No paths but file names of
// qclone's own (the mismatch file).
func summaryV6(s copier.Snapshot) []string {
	var out []string
	if n := s.FilesDone - s.FilesRescued; n > 0 || s.Signed+s.SigReused > 0 {
		l := "qclone: hashes (SHA-256 and BLAKE3, salted)"
		switch {
		case s.Signing && s.SignFailed > 0:
			l += fmt.Sprintf(" signed for %s, %s couldn't be (left unsigned)", Count(s.Signed+s.SigReused), Count(s.SignFailed))
		case s.Signing:
			l += fmt.Sprintf(" signed in the Secure Enclave: %s made", Count(s.Signed))
			if s.Signed > 0 && s.SignTime > 0 {
				l += fmt.Sprintf(" (%.0f a second)", float64(s.Signed)/s.SignTime.Seconds())
			}
			if s.SigReused > 0 {
				l += fmt.Sprintf(", %s reused from the source", Count(s.SigReused))
			}
		default:
			l += ", not signed"
		}
		if s.Verified > 0 {
			l += fmt.Sprintf("; %s read back and checked (--verify)", Count(s.Verified))
		}
		l += fmt.Sprintf("; the source got the same record on %s", plural(int(s.SrcRecords), "file"))
		if s.SrcHad > 0 {
			l += fmt.Sprintf(" (%s had it already)", Count(s.SrcHad))
		}
		switch {
		case s.SrcHeld > 0 && s.SrcProblem != "":
			l += fmt.Sprintf(", and none on %s: the source has a problem", Count(s.SrcHeld))
		case s.SrcHeld > 0:
			l += fmt.Sprintf(", and not on %s that changed since", Count(s.SrcHeld))
		}
		if s.SrcRefused > 0 {
			l += fmt.Sprintf("; %s refused it (read-only?)", Count(s.SrcRefused))
		}
		out = append(out, l+".")
	}
	if s.HashDiffers > 0 {
		out = append(out, fmt.Sprintf("qclone: %s copied though size and time matched: their hashes didn't.", plural(int(s.HashDiffers), "file")))
	}
	if s.Phase != "" {
		l := fmt.Sprintf("qclone: spinning source: %s", plural(s.Sweeps, "sweep"))
		if s.SkippedRanges > 0 {
			l += fmt.Sprintf(", %s skipped (%s); the gentle return got back %s, the grind %s", plural(int(s.SkippedRanges), "range"), Bytes(s.SkippedBytes), Bytes(s.Returned), Bytes(s.Ground))
		} else {
			l += ", nothing skipped"
		}
		if s.ERC != "" {
			l += "; error recovery: " + s.ERC
		}
		out = append(out, l+".")
	}
	if s.Ordered {
		l := fmt.Sprintf("qclone: spinning destination: written in the %s layout, one file after another, in %s", s.Layout, batches(s.Batches))
		if s.Batches > 0 {
			l += fmt.Sprintf(" (flushes %s in all)", s.FlushTime.Round(time.Millisecond))
		}
		l += "; the buffer peaked at " + Bytes(s.BufferPeak)
		out = append(out, l+".")
		if n := s.LandedAdjacent + s.LandedApart; n > 0 || s.LandedSplit > 0 {
			out = append(out, fmt.Sprintf("qclone: on the destination's disk, %s of %s landed right after the file before; %s in more than one piece.",
				Count(s.LandedAdjacent), plural(int(n), "file"), plural(int(s.LandedSplit), "file")))
		}
	}
	if s.Mismatches > 0 {
		out = append(out, fmt.Sprintf("qclone: %s don't match their own hashes: listed in %s.", plural(int(s.Mismatches), "source file"), filepath.Base(s.MismatchFile)))
	}
	switch {
	case s.DstProblem != "":
		out = append(out, "qclone: stopped: the destination has a problem ("+s.DstProblem+"); nothing more was written to it.")
	case s.SrcProblem != "":
		out = append(out, "qclone: the source has a problem ("+s.SrcProblem+"): nothing was written to it.")
	}
	return out
}

func batches(n int64) string {
	if n == 1 {
		return "1 batch"
	}
	return Count(n) + " batches"
}
