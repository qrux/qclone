package copier

// Before a spinning source is read (spec v6.2 5.6.6, 6.1): its SMART pending
// sectors (above zero is the problem state), then, unless it has a problem,
// a cap on its own error recovery, so a weak sector costs seconds and not a
// minute: SCT ERC at 7 seconds (smartctl -l scterc,70,70). Both need
// smartctl, and an enclosure that passes the commands through; whatever
// comes of it is reported, never fatal. Never on a destination. The cap
// lasts until the drive is powered off.

import (
	"context"
	"encoding/json"
	"fmt"
	"os/exec"
	"strings"
	"time"
)

// smartctlRun runs smartctl with a time limit; tests replace it.
var smartctlRun = func(args ...string) ([]byte, error) {
	path, err := exec.LookPath("smartctl")
	if err != nil {
		for _, p := range []string{"/opt/homebrew/sbin/smartctl", "/usr/local/sbin/smartctl", "/usr/sbin/smartctl"} {
			if _, err2 := exec.LookPath(p); err2 == nil {
				path, err = p, nil
				break
			}
		}
	}
	if err != nil {
		return nil, errNoSmartctl
	}
	ctx, cancel := context.WithTimeout(context.Background(), 15*time.Second)
	defer cancel()
	return exec.CommandContext(ctx, path, args...).Output()
}

var errNoSmartctl = fmt.Errorf("smartctl isn't installed")

// prepareSpinner checks the source's SMART and caps its error recovery.
func (e *Engine) prepareSpinner() {
	sw := e.sw
	switch {
	case e.opt.Sim != nil:
		sw.erc = "not tried (a simulated disk)"
		return
	case e.srcDev == nil:
		sw.erc = "not tried (the source is on more than one disk)"
		return
	}
	dev := "/dev/" + e.srcDev.view.Info.Name
	if out, err := smartctlRun("-A", "-j", dev); err == nil || len(out) > 0 {
		if n, ok := pendingSectors(out); ok && n > 0 {
			e.srcTrouble(fmt.Sprintf("SMART: %d pending sectors", n))
		}
	}
	switch {
	case e.opt.NoERC:
		sw.erc = "not tried (--no-erc)"
	case e.srcProblem.on.Load():
		sw.erc = "not tried: the source has a problem, and qclone writes nothing to it, settings included"
	default:
		out, err := smartctlRun("-l", "scterc,70,70", dev)
		text := string(out)
		switch {
		case err == errNoSmartctl:
			sw.erc = "not tried: smartctl isn't installed"
		case strings.Contains(text, "Read: 70 (7.0 seconds)") || strings.Contains(text, "Read:     70 (7.0 seconds)"):
			sw.erc = "capped at 7 s"
		case strings.Contains(strings.ToLower(text), "not supported"):
			sw.erc = "the drive doesn't support it"
		default:
			sw.erc = "smartctl couldn't reach the drive (an enclosure that doesn't pass it through?)"
		}
	}
}

// pendingSectors reads SMART attribute 197 (Current_Pending_Sector) from
// smartctl's JSON.
func pendingSectors(out []byte) (int64, bool) {
	var j struct {
		ATA struct {
			Table []struct {
				ID  int `json:"id"`
				Raw struct {
					Value int64 `json:"value"`
				} `json:"raw"`
			} `json:"table"`
		} `json:"ata_smart_attributes"`
	}
	if json.Unmarshal(out, &j) != nil {
		return 0, false
	}
	for _, a := range j.ATA.Table {
		if a.ID == 197 {
			return a.Raw.Value, true
		}
	}
	return 0, false
}
