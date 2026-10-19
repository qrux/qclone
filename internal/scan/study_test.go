package scan

import (
	"crypto/sha256"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"testing"

	"qclone/internal/cdc"
	"qclone/internal/sim"
)

// studyGrammar is 5.21.7, line by line, for a block with one root.
var studyGrammar = []string{
	`--- qclone mask study 2 ---`,
	`version qclone test`,
	`status (complete|partial interrupted|partial memory)`,
	`chunker fastcdc min 16384 normal 65536 max 262144 gear revfs-splitmix64`,
	`roots 1`,
	`root 1 fs [a-z0-9]+ profile (ssd|hdd) atime (noatime|read-only|ignored)`,
	`files \d+`,
	`bytes \d+`,
	`not_read dataless \d+ unreadable \d+ changed \d+`,
	`sizes 0 \d+ 1B-4KiB \d+ 4KiB-64KiB \d+ 64KiB-1MiB \d+ 1MiB-16MiB \d+ 16MiB-256MiB \d+ 256MiB-4GiB \d+ 4GiB\+ \d+`,
	`wholefile distinct_bytes \d+`,
}

func candLines() []string {
	var out []string
	for _, c := range cdc.Candidates {
		out = append(out,
			fmt.Sprintf(`candidate %s mask_s 0x%016x mask_l 0x%016x chunks \d+ distinct \d+ distinct_bytes \d+ dup_bytes \d+ object_bytes \d+ mean \d+ sd \d+`, c.Name, c.MaskS, c.MaskL),
			fmt.Sprintf(`lengths %s tail \d+ 16K-32K \d+ 32K-64K \d+ 64K-128K \d+ 128K-256K \d+ 256K \d+`, c.Name))
	}
	for i := 1; i <= 6; i++ {
		out = append(out, fmt.Sprintf(`rank %d [a-z0-9-]+ object_bytes \d+ vs_default -?\d+`, i))
	}
	return append(out, `verdict (default stays|switch to [a-z0-9-]+|none partial)`, `time seconds \d+ bound (cpu|disk)`, `--- end 32 lines ---`)
}

func checkGrammar(t *testing.T, block string) []string {
	t.Helper()
	ls := strings.Split(strings.TrimSuffix(block, "\n"), "\n")
	want := append(append([]string(nil), studyGrammar...), candLines()...)
	if len(ls) != len(want) {
		t.Fatalf("%d lines, want %d:\n%s", len(ls), len(want), block)
	}
	for i, l := range ls {
		if !regexp.MustCompile("^" + want[i] + "$").MatchString(l) {
			t.Errorf("line %d %q doesn't fit %q", i+1, l, want[i])
		}
	}
	return ls
}

// The words a block may hold: the grammar's, the candidates' names, and
// numbers.
func allowedTokens(t *testing.T, ls []string) {
	t.Helper()
	ok := map[string]bool{}
	for _, w := range strings.Fields(strings.Join(append(studyGrammar, candLines()...), " ")) {
		ok[w] = true
	}
	for _, w := range []string{"complete", "partial", "interrupted", "memory", "ssd", "hdd", "noatime", "read-only", "ignored", "default", "stays", "switch", "to", "none", "cpu", "disk", "apfs", "hfs", "unknown", "qclone", "test", "4GiB+"} {
		ok[w] = true
	}
	for _, c := range cdc.Candidates {
		ok[c.Name] = true
	}
	num := regexp.MustCompile(`^-?\d+$|^0x[0-9a-f]{16}$`)
	for _, l := range ls {
		for _, w := range strings.Fields(l) {
			if !ok[w] && !num.MatchString(w) {
				t.Errorf("a token outside the grammar: %q in %q", w, l)
			}
		}
	}
}

// The study (10.18): its block parses by the grammar, holds none of the
// fixture's names, no extension and nothing outside the grammar; each
// candidate's numbers equal a slow reimplementation's; spread-nc2's chunks,
// distinct chunks and distinct bytes equal a full scan's; the file equals
// the terminal's block.
func TestMaskStudy(t *testing.T) {
	fx := makeFixture(t, false)
	out := t.TempDir()
	o := opts(newRecorder(t, fx.root, fx.fifo), out, fx.root)
	o.Mode, o.MaskStats = Study, filepath.Join(out, "mask.txt")
	_, _, term, err := run(t, o)
	if err != nil {
		t.Fatal(err)
	}
	b, _ := os.ReadFile(o.MaskStats)
	block := string(b)
	if !strings.Contains(term, block) {
		t.Errorf("the file isn't the block on the terminal:\n%s\n---\n%s", block, term)
	}
	ls := checkGrammar(t, block)
	allowedTokens(t, ls)
	for _, n := range fx.names {
		if strings.Contains(block, n) || strings.Contains(block, filepath.Base(fx.root)) {
			t.Errorf("the block names %q", n)
		}
	}
	for _, e := range []string{"cr2", "gz", "txt", "bin"} {
		if regexp.MustCompile(`\b` + e + `\b`).MatchString(block) {
			t.Errorf("the block holds the extension %s", e)
		}
	}
	if ls[2] != "status complete" {
		t.Errorf("third line %q", ls[2])
	}
	// The slow reimplementation: every regular file that reads, once per
	// inode; each candidate's cuts; distinct chunks by their bytes.
	got := map[string][]int64{}
	for _, l := range ls {
		f := strings.Fields(l)
		if f[0] == "candidate" {
			var nums []int64
			for i := 7; i < len(f); i += 2 {
				v, _ := strconv.ParseInt(f[i], 10, 64)
				nums = append(nums, v)
			}
			got[f[1]] = nums // chunks distinct distinct_bytes dup_bytes object_bytes mean sd
		}
	}
	ref := reference(t, fx.root, false)
	for _, c := range cdc.Candidates {
		var chunks, distinct, dbytes, total int64
		seen := map[[32]byte]bool{}
		inode := map[[2]uint64]bool{}
		filepath.Walk(fx.root, func(p string, fi os.FileInfo, err error) error {
			if err != nil || !fi.Mode().IsRegular() {
				return nil
			}
			m := metaOf(fi)
			if inode[[2]uint64{m.dev, m.ino}] {
				return nil
			}
			inode[[2]uint64{m.dev, m.ino}] = true
			data, err := os.ReadFile(p)
			if err != nil {
				return nil
			}
			total += int64(len(data))
			prev := 0
			for _, end := range cdc.Cuts(data, c.Params) {
				h := sha256.Sum256(data[prev:end])
				chunks++
				if !seen[h] {
					seen[h] = true
					distinct++
					dbytes += int64(end - prev)
				}
				prev = end
			}
			return nil
		})
		g := got[c.Name]
		want := []int64{chunks, distinct, dbytes, total - dbytes, dbytes + 28*distinct}
		for i := range want {
			if g[i] != want[i] {
				t.Errorf("%s: field %d is %d, want %d", c.Name, i, g[i], want[i])
			}
		}
		if c.Name == "spread-nc2" && (g[0] != ref.Chunks || g[1] != ref.Distinct || g[2] != ref.DistinctBytes) {
			t.Errorf("spread-nc2's chunks %v differ from a full scan's (%d, %d, %d)", g[:3], ref.Chunks, ref.Distinct, ref.DistinctBytes)
		}
	}
}

// A stopped study writes its file anyway, marked partial, with no verdict
// (10.18).
func TestMaskStudyStopped(t *testing.T) {
	for _, c := range []struct {
		why, status string
	}{{"interrupt", "partial interrupted"}, {"memory", "partial memory"}} {
		var extra func(string)
		if c.why == "memory" { // enough small files that the tables pass 1 MiB
			extra = func(root string) {
				for i := 0; i < 6000; i++ {
					write(t, filepath.Join(root, "many", fmt.Sprint(i/500), fmt.Sprintf("f%04d", i)), []byte(fmt.Sprint(i)))
				}
			}
		}
		fx := makeFixtureWith(t, false, extra)
		out := t.TempDir()
		o := opts(newRecorder(t, fx.root, fx.fifo), out, fx.root)
		o.Mode, o.MaskStats = Study, filepath.Join(out, "mask.txt")
		var s *Scan
		hookScan = &s
		why := c.why
		o.Hooks = &Hooks{AfterFiles: 6, Pause: func() { s.Stop(why) }}
		if c.why == "memory" {
			o.Hooks = nil
			o.Buffer = 1 << 20
			o.Sim = map[int]sim.Drive{0: sim.NewHDD(fastSpinning())}
		}
		_, res, _, err := run(t, o)
		hookScan = nil
		if err != nil {
			t.Fatal(err)
		}
		if want := map[string]int{"interrupt": 130, "memory": 3}[c.why]; res.Code != want {
			t.Errorf("%s: exit %d, want %d", c.why, res.Code, want)
		}
		b, _ := os.ReadFile(o.MaskStats)
		ls := checkGrammar(t, string(b))
		if ls[2] != "status "+c.status || !strings.HasPrefix(ls[len(ls)-3], "verdict none partial") {
			t.Errorf("%s: %q, %q", c.why, ls[2], ls[len(ls)-3])
		}
	}
}

// The winner rule (5.21.8), on made-up numbers.
func TestWinnerRule(t *testing.T) {
	bytes := []int64{1_000_000_000, 4_000_000_000}
	for _, c := range []struct {
		name    string
		objects [][]int64
		want    int
	}{
		{"the default is best", [][]int64{{100, 200, 300, 400, 500, 600}, {100, 200, 300, 400, 500, 600}}, 0},
		{"a 0.05% saving: the default stays",
			[][]int64{{900_000_000, 900_000_000, 899_750_000, 900_000_000, 900_000_000, 900_000_000}, {3_600_000_000, 3_600_000_000, 3_599_750_000, 3_600_000_000, 3_600_000_000, 3_600_000_000}}, 0},
		{"a 1% saving on both: it switches",
			[][]int64{{900_000_000, 900_000_000, 890_000_000, 900_000_000, 900_000_000, 900_000_000}, {3_600_000_000, 3_600_000_000, 3_560_000_000, 3_600_000_000, 3_600_000_000, 3_600_000_000}}, 2},
		{"best on the mean but worse on one data set: the default stays",
			[][]int64{{900_000_000, 900_000_000, 800_000_000, 900_000_000, 900_000_000, 900_000_000}, {3_600_000_000, 3_600_000_000, 3_610_000_000, 3_600_000_000, 3_600_000_000, 3_600_000_000}}, 0},
		{"a tie goes to the earlier candidate",
			[][]int64{{1000, 1000, 900, 900, 1000, 1000}, {1000, 1000, 900, 900, 1000, 1000}}, 2},
	} {
		b := bytes
		if c.name == "a tie goes to the earlier candidate" || c.name == "the default is best" {
			b = []int64{10_000, 10_000}
		}
		if got := Winner(c.objects, b); got != c.want {
			t.Errorf("%s: winner %d, want %d", c.name, got, c.want)
		}
	}
}
