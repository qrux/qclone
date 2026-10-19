package scan

import (
	"fmt"
	"time"
)

// finish freezes the counts, writes the named outputs, and shows the
// summary. On a stop, what's written is what the scan had, marked partial
// (5.18.5-6); the error file is kept, as every file the user named is.
func (s *Scan) finish() Result {
	s.applyMu.Lock()
	s.frozen = true
	s.applyMu.Unlock()
	s.finished.Store(true)
	if f := s.opt.BeforeSummary; f != nil {
		f() // the full-screen display comes down, so what follows stays on screen
	}
	if s.stopped() != "" && (s.duplog != nil || s.stats != nil) {
		s.say("stopped; writing the partial %s", map[bool]string{true: "dup log", false: "numbers"}[s.duplog != nil])
	}
	switch s.opt.Mode {
	case Study:
		block := s.studyBlock(int64(time.Since(s.started) / time.Second))
		if o := s.stats; o != nil {
			if err := writeLines(o, block); err != nil {
				s.errs.Log("write", o.path, fmt.Errorf("the mask-stats file couldn't be written: %s", why(err)))
			}
		}
		for _, l := range block {
			s.say("%s", l)
		}
	default:
		rep := s.buildReport()
		if s.duplog != nil {
			if err := s.writeDupLog(rep); err != nil {
				s.errs.Log("write", s.duplog.path, fmt.Errorf("the dup log couldn't be written: %s", why(err)))
			}
		}
		s.summary(rep)
	}
	s.errs.Close()
	s.closeOutputs()
	s.closeDisks()
	return Result{Code: s.code()}
}

// writeLines writes the mask-stats file: the block, as on the terminal.
func writeLines(o *output, lines []string) error {
	for _, l := range lines {
		if _, err := o.f.WriteString(l + "\n"); err != nil {
			return err
		}
	}
	if err := o.f.Sync(); err != nil {
		return err
	}
	err := o.f.Close()
	o.f = nil
	return err
}
