package cdc

import (
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"fmt"
	"math/bits"
	"math/rand/v2"
	"os"
	"slices"
	"strings"
	"testing"

	"qclone/internal/blake3"
)

// gen is spec 5.8.9's generator: splitmix64 with seed s, each 64-bit output
// emitted little-endian. A trailing partial block is cut short.
type gen struct{ x uint64 }

func (g *gen) fill(b []byte) {
	var tmp [8]byte
	for len(b) > 0 {
		g.x += 0x9E3779B97F4A7C15
		z := g.x
		z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9
		z = (z ^ (z >> 27)) * 0x94D049BB133111EB
		z ^= z >> 31
		if len(b) >= 8 {
			binary.LittleEndian.PutUint64(b, z)
			b = b[8:]
			continue
		}
		binary.LittleEndian.PutUint64(tmp[:], z)
		b = b[copy(b, tmp[:]):]
	}
}

func genBytes(seed uint64, n int) []byte {
	b := make([]byte, n)
	g := gen{seed}
	g.fill(b)
	return b
}

// vector is one of spec 5.8.9's test inputs with its pinned cuts.
type vector struct {
	name string
	data []byte
	cuts []int
}

var v1Lens = []int{37106, 63538, 65589, 75724, 105338, 67744, 83471, 72372,
	31034, 69556, 75291, 73044, 65702, 70091, 66607, 26369}

var v1Cuts = []int{37106, 100644, 166233, 241957, 347295, 415039, 498510,
	570882, 601916, 671472, 746763, 819807, 885509, 955600, 1022207, 1048576}

func vectors() []vector {
	v1 := genBytes(0, 1<<20)
	v2 := slices.Concat(v1[:100000], []byte{0x5A}, v1[100000:])
	v2Cuts := []int{v1Cuts[0]}
	for _, o := range v1Cuts[1:] {
		v2Cuts = append(v2Cuts, o+1)
	}
	return []vector{
		{"V1", v1, v1Cuts},
		{"V2", v2, v2Cuts},
		{"V3", make([]byte, 1<<20), []int{262144, 524288, 786432, 1048576}},
		{"V4", v1[:16383], []int{16383}},
		{"V5", v1[:16384], []int{16384}},
		{"V6", v1[:16385], []int{16385}},
		{"V7", v1[:66536], []int{37106, 66536}},
		{"empty", nil, nil},
	}
}

// pinnedNames are the unkeyed BLAKE3-256 names of each vector's chunks, in
// order, computed with internal/blake3 on Q's Mac the first time the vectors
// ran (spec 5.8.9) and pinned here.
var pinnedNames = map[string][]string{
	"V1": {
		"429bf087f42b271d829e0b3b1ed01ea708ad692a0d0b60f096eb0599d1ae8408",
		"c8c95d993f998fa9c21d46ef1af9c9f41a1e59e10431092a8b19e804e6b3b138",
		"543de6feda4383aaa703f54342ab4c7cdae39899643fc9cd93583b3ab9390928",
		"35df78457265532c678038bada673ed5e645ac8e11c236349103d73358edcda6",
		"5face64bbecdb363d429b7e4d4bafe44af4f2816890365ba83201a685809de0f",
		"acad7aaa926fad756fbe7188277e12fcbea01a7895d7e7c15f6be9fbbd64ddf7",
		"3c553e7e2962d71ac89756ea6ba085d6a64a5598e147cd92849c94b44edb42ff",
		"d73541a82d3ace1a6dc2143e71891cde9c16a759c253fc9cc716acb08b59c61b",
		"a96dce3c7b05d4b547d76333f61bafd0678f2c1f97d0936c0996544355b2bca8",
		"6aa8d40f71acf034b036ddd610cb9c2371bccc8bcfcce7d202f170f87ce90cec",
		"ce48e4181d97552a254be85a782ead4ac4e76fe94dc0028bbe49e6c0d3d856fc",
		"427ffabf6a6278bcb3d7c33fe595d5a642a2491c3c1da543a5ee640ee398afaa",
		"947fa7cd4a2068b69b87044d614cb0881d0a5aef656cd3a3f9da3e0caa41bcc1",
		"df949c07f7097b341cd499b5e3e66b16afc25816ec9280dd737950f5b5291539",
		"8f4cd5606c0640cef943789d088b72ae7c593b5b13a1e6a47401d82349ed732c",
		"712ff3a81dcebe59d997cc815575b61e5355cc835c4e5804da69fc6268dc99fa",
	},
	"V2": {
		"429bf087f42b271d829e0b3b1ed01ea708ad692a0d0b60f096eb0599d1ae8408",
		"44c53a32baa7b09fe4706f062331308981cad6d8c15c8c77c80aa9ce248f6ddc",
		"543de6feda4383aaa703f54342ab4c7cdae39899643fc9cd93583b3ab9390928",
		"35df78457265532c678038bada673ed5e645ac8e11c236349103d73358edcda6",
		"5face64bbecdb363d429b7e4d4bafe44af4f2816890365ba83201a685809de0f",
		"acad7aaa926fad756fbe7188277e12fcbea01a7895d7e7c15f6be9fbbd64ddf7",
		"3c553e7e2962d71ac89756ea6ba085d6a64a5598e147cd92849c94b44edb42ff",
		"d73541a82d3ace1a6dc2143e71891cde9c16a759c253fc9cc716acb08b59c61b",
		"a96dce3c7b05d4b547d76333f61bafd0678f2c1f97d0936c0996544355b2bca8",
		"6aa8d40f71acf034b036ddd610cb9c2371bccc8bcfcce7d202f170f87ce90cec",
		"ce48e4181d97552a254be85a782ead4ac4e76fe94dc0028bbe49e6c0d3d856fc",
		"427ffabf6a6278bcb3d7c33fe595d5a642a2491c3c1da543a5ee640ee398afaa",
		"947fa7cd4a2068b69b87044d614cb0881d0a5aef656cd3a3f9da3e0caa41bcc1",
		"df949c07f7097b341cd499b5e3e66b16afc25816ec9280dd737950f5b5291539",
		"8f4cd5606c0640cef943789d088b72ae7c593b5b13a1e6a47401d82349ed732c",
		"712ff3a81dcebe59d997cc815575b61e5355cc835c4e5804da69fc6268dc99fa",
	},
	"V3": {
		"86bb2b521a10612d5a1d38204fac4fa632466d1866144d8a6a7e3afc050ce7ae",
		"86bb2b521a10612d5a1d38204fac4fa632466d1866144d8a6a7e3afc050ce7ae",
		"86bb2b521a10612d5a1d38204fac4fa632466d1866144d8a6a7e3afc050ce7ae",
		"86bb2b521a10612d5a1d38204fac4fa632466d1866144d8a6a7e3afc050ce7ae",
	},
	"V4": {
		"aa4cb47715f921db15476e09226bad928c9dd558ae235fa4b57b98ff4680669a",
	},
	"V5": {
		"17702d5325d8f7e609a4c999cf85f6a71ee45f900e24eac0d650582cdace0092",
	},
	"V6": {
		"4b43fdb2cd4562195cbb117e07c4b36d07f24d8fb7a09c23cb81612de57fc8da",
	},
	"V7": {
		"429bf087f42b271d829e0b3b1ed01ea708ad692a0d0b60f096eb0599d1ae8408",
		"11dceedc6f9795c936efc65203199777186d34b17ab1f05e1cb5fad0b2ee9b61",
	},
	"empty": nil,
}

// streamCuts feeds data to a chunker step bytes at a time and returns the
// end offset and kind of every chunk.
func streamCuts(data []byte, step int, p Params) (cuts []int, hows []Cut) {
	c := New(p)
	for start := 0; start < len(data); start += step {
		b := data[start:min(start+step, len(data))]
		at := start // offset in data of b[0]
		for {
			n, how := c.Next(b)
			if n < 0 {
				break
			}
			at += n
			b = b[n:]
			cuts = append(cuts, at)
			hows = append(hows, how)
		}
	}
	if c.Pending() > 0 {
		cuts = append(cuts, len(data))
		hows = append(hows, ByEnd)
	}
	return
}

// naiveCuts is spec 5.8.4's pseudocode transcribed one byte at a time, as a
// slow, obvious check on the fast loop.
func naiveCuts(data []byte, p Params) []int {
	var cuts []int
	var h uint64
	i := 0
	for pos, c := range data {
		if i >= Min {
			h = h<<1 + Gear[c]
			mask := p.MaskS
			if i >= Normal {
				mask = p.MaskL
			}
			if h&mask == 0 {
				cuts = append(cuts, pos)
				h, i = 0, 0
			}
		}
		i++
		if i == Max {
			cuts = append(cuts, pos+1)
			h, i = 0, 0
		}
	}
	if i > 0 {
		cuts = append(cuts, len(data))
	}
	return cuts
}

func TestGear(t *testing.T) {
	if Gear[0] != 0x6e789e6aa1b965f4 || Gear[1] != 0x06c45d188009454f || Gear[255] != 0xcbdc6d34b7c7534d {
		t.Fatalf("gear check values: %#016x %#016x %#016x", Gear[0], Gear[1], Gear[255])
	}
	var b []byte
	for _, g := range Gear {
		b = binary.LittleEndian.AppendUint64(b, g)
	}
	sum := sha256.Sum256(b)
	if got := hex.EncodeToString(sum[:]); got != "d29093e6712e90f0bc37a7f04c5354412a53527b1c94cba195bdba6a7158a4d1" {
		t.Fatalf("gear table SHA-256 %s", got)
	}
}

func bitList(m uint64) []int {
	var out []int
	for b := 0; b < 64; b++ {
		if m>>b&1 == 1 {
			out = append(out, b)
		}
	}
	return out
}

func TestMasks(t *testing.T) {
	for _, tc := range []struct {
		k    int
		want uint64
		bits []int
	}{
		{18, 0x2525252525250000, []int{16, 18, 21, 24, 26, 29, 32, 34, 37, 40, 42, 45, 48, 50, 53, 56, 58, 61}},
		{14, 0x1224491224490000, []int{16, 19, 22, 26, 29, 33, 36, 40, 43, 46, 50, 53, 57, 60}},
		{17, 0x2492924949250000, []int{16, 18, 21, 24, 27, 30, 32, 35, 38, 41, 44, 47, 49, 52, 55, 58, 61}},
		{15, 0x1249124912490000, []int{16, 19, 22, 25, 28, 32, 35, 38, 41, 44, 48, 51, 54, 57, 60}},
	} {
		m := Spread(tc.k)
		if m != tc.want {
			t.Errorf("Spread(%d) = %#016x, want %#016x", tc.k, m, tc.want)
		}
		if bits.OnesCount64(m) != tc.k || !slices.Equal(bitList(m), tc.bits) {
			t.Errorf("Spread(%d) bits %v, want %v", tc.k, bitList(m), tc.bits)
		}
	}
	if MaskS != 0x2525252525250000 || MaskL != 0x1224491224490000 {
		t.Errorf("MaskS %#016x MaskL %#016x", MaskS, MaskL)
	}
	if bits.OnesCount64(MaskS) != 18 || bits.OnesCount64(MaskL) != 14 {
		t.Errorf("mask bit counts %d %d", bits.OnesCount64(MaskS), bits.OnesCount64(MaskL))
	}
	if Default != (Params{MaskS, MaskL}) {
		t.Errorf("Default %+v", Default)
	}
}

func TestCandidates(t *testing.T) {
	ones := ^uint64(0)
	want := []Candidate{
		{"spread-nc2", Params{Spread(18), Spread(14)}},
		{"spread-nc1", Params{Spread(17), Spread(15)}},
		{"high-nc2", Params{ones << 46, ones << 50}},
		{"high-nc1", Params{ones << 47, ones << 49}},
		{"low-nc2", Params{1<<18 - 1, 1<<14 - 1}},
		{"low-nc1", Params{1<<17 - 1, 1<<15 - 1}},
	}
	if !slices.Equal(Candidates, want) {
		t.Fatalf("Candidates %+v\nwant %+v", Candidates, want)
	}
	// The table's hex, as written in spec 5.21.4.
	hexes := []string{
		"0x2525252525250000 0x1224491224490000",
		"0x2492924949250000 0x1249124912490000",
		"0xffffc00000000000 0xfffc000000000000",
		"0xffff800000000000 0xfffe000000000000",
		"0x000000000003ffff 0x0000000000003fff",
		"0x000000000001ffff 0x0000000000007fff",
	}
	for i, c := range Candidates {
		if got := fmt.Sprintf("0x%016x 0x%016x", c.MaskS, c.MaskL); got != hexes[i] {
			t.Errorf("%s: %s, want %s", c.Name, got, hexes[i])
		}
		nc := 2
		if strings.HasSuffix(c.Name, "nc1") {
			nc = 1
		}
		if bits.OnesCount64(c.MaskS) != 16+nc || bits.OnesCount64(c.MaskL) != 16-nc {
			t.Errorf("%s: %d and %d bits", c.Name, bits.OnesCount64(c.MaskS), bits.OnesCount64(c.MaskL))
		}
	}
}

func TestGenerator(t *testing.T) {
	v1 := genBytes(0, 1<<20)
	if !slices.Equal(v1[:8], []byte{0xaf, 0xcd, 0x1d, 0x7b, 0x39, 0xa8, 0x20, 0xe2}) {
		t.Fatalf("first 8 bytes % x", v1[:8])
	}
	sum := sha256.Sum256(v1)
	if got := hex.EncodeToString(sum[:]); got != "bc9d1d01517351f3e2c02d32495b3bfbcba5ec54e5f1a44b06f51755d0086a01" {
		t.Fatalf("V1 SHA-256 %s", got)
	}
}

func lengths(cuts []int) []int {
	var out []int
	prev := 0
	for _, c := range cuts {
		out = append(out, c-prev)
		prev = c
	}
	return out
}

func TestVectors(t *testing.T) {
	for _, v := range vectors() {
		got := Cuts(v.data, Default)
		if !slices.Equal(got, v.cuts) {
			t.Errorf("%s: cuts %v, want %v", v.name, got, v.cuts)
		}
		if n := naiveCuts(v.data, Default); !slices.Equal(n, v.cuts) {
			t.Errorf("%s: naive cuts %v, want %v", v.name, n, v.cuts)
		}
		var names []string
		prev := 0
		for _, c := range got {
			sum := blake3.Sum256(v.data[prev:c])
			names = append(names, hex.EncodeToString(sum[:]))
			prev = c
		}
		if !slices.Equal(names, pinnedNames[v.name]) {
			t.Errorf("%s: chunk names %q, want %q", v.name, names, pinnedNames[v.name])
		}
	}
	// The insertion in V2 changes only the chunk that holds it.
	v1n, v2n := pinnedNames["V1"], pinnedNames["V2"]
	if len(v1n) != len(v2n) || v1n[1] == v2n[1] || !slices.Equal(v1n[:1], v2n[:1]) || !slices.Equal(v1n[2:], v2n[2:]) {
		t.Errorf("V2's names don't differ from V1's in exactly the second chunk")
	}
	if got := lengths(v1Cuts); !slices.Equal(got, v1Lens) {
		t.Errorf("V1 lengths %v, want %v", got, v1Lens)
	}
}

func TestStreaming(t *testing.T) {
	for _, v := range vectors() {
		for _, step := range []int{1, 7, 4096, 65537, 262145} {
			cuts, hows := streamCuts(v.data, step, Default)
			if !slices.Equal(cuts, v.cuts) {
				t.Errorf("%s fed %d at a time: cuts %v, want %v", v.name, step, cuts, v.cuts)
			}
			if v.name == "V3" && !slices.Equal(hows, []Cut{ByMax, ByMax, ByMax, ByMax}) {
				t.Errorf("V3 fed %d at a time: cut by %v, want MAX each", step, hows)
			}
			if v.name == "V1" && (hows[len(hows)-1] != ByEnd || slices.Contains(hows[:len(hows)-1], ByMax)) {
				t.Errorf("V1 fed %d at a time: cut by %v", step, hows)
			}
		}
	}
}

// TestRandomFeeds checks every candidate's masks against the naive loop, with
// buffers of random sizes, on data that cuts often (repeats, low entropy) and
// data that doesn't.
func TestRandomFeeds(t *testing.T) {
	r := rand.New(rand.NewPCG(1, 2))
	inputs := [][]byte{genBytes(7, 3<<20), make([]byte, 600000)}
	low := make([]byte, 2<<20)
	for i := range low {
		low[i] = byte(r.IntN(3))
	}
	inputs = append(inputs, low)
	for _, cand := range Candidates {
		for k, data := range inputs {
			want := naiveCuts(data, cand.Params)
			if got := Cuts(data, cand.Params); !slices.Equal(got, want) {
				t.Fatalf("%s input %d: Cuts differs from naive", cand.Name, k)
			}
			c := New(cand.Params)
			var got []int
			off, pend := 0, 0
			for off < len(data) {
				b := data[off:min(off+1+r.IntN(300000), len(data))]
				at := off
				off += len(b)
				for {
					n, _ := c.Next(b)
					if n < 0 {
						pend += len(b)
						break
					}
					at += n
					pend += n
					if pend < 1 || pend > Max {
						t.Fatalf("%s input %d: chunk of %d bytes", cand.Name, k, pend)
					}
					got = append(got, at)
					b, pend = b[n:], 0
				}
				if c.Pending() != pend {
					t.Fatalf("%s input %d: Pending %d, want %d", cand.Name, k, c.Pending(), pend)
				}
			}
			if c.Pending() > 0 {
				got = append(got, len(data))
			}
			if !slices.Equal(got, want) {
				t.Fatalf("%s input %d: random feeds differ from naive", cand.Name, k)
			}
		}
	}
}

func TestReset(t *testing.T) {
	v1 := genBytes(0, 1<<20)
	c := New(Default)
	c.Next(v1[:50000])
	c.Reset()
	if c.Pending() != 0 {
		t.Fatalf("Pending after Reset: %d", c.Pending())
	}
	if n, how := c.Next(v1); n != 37106 || how != ByTest {
		t.Fatalf("after Reset: %d %v", n, how)
	}
}

// TestExpectedSize is spec 5.8.6's measurement on 1 GiB of the generator's
// output with seed 0. The spec reports 14,387 chunks, 74,633 bytes on
// average, but that doesn't reproduce: this package and testdata's C
// reference, run on the same stream, both give 14,360 chunks, 74,773.1 bytes
// on average, against an exact expectation of 74,784.8 bytes (14,357.8
// chunks), so 14,360 is what's pinned here.
func TestExpectedSize(t *testing.T) {
	if testing.Short() {
		t.Skip("1 GiB; skipped with -short")
	}
	const total = 1 << 30
	g := gen{0}
	buf := make([]byte, 1<<20)
	c := New(Default)
	chunks := 0
	for done := 0; done < total; done += len(buf) {
		g.fill(buf)
		b := buf
		for {
			n, _ := c.Next(b)
			if n < 0 {
				break
			}
			chunks++
			b = b[n:]
		}
	}
	if c.Pending() > 0 {
		chunks++
	}
	t.Logf("1 GiB: %d chunks, %.1f bytes on average", chunks, float64(total)/float64(chunks))
	if chunks != 14360 {
		t.Errorf("%d chunks, want 14,360", chunks)
	}
}

// TestPrintCuts writes every vector's cuts to the file named by
// CDC_CUTS_OUT, in the format testdata/fastcdc_ref.c prints, so
// testdata/cdc-vectors.sh can diff the two: one line per vector, its name,
// its number of chunks, then each chunk's end offset.
func TestPrintCuts(t *testing.T) {
	out := os.Getenv("CDC_CUTS_OUT")
	if out == "" {
		t.Skip("CDC_CUTS_OUT not set")
	}
	var sb strings.Builder
	for _, v := range vectors() {
		cuts := Cuts(v.data, Default)
		fmt.Fprintf(&sb, "%s %d", v.name, len(cuts))
		for _, c := range cuts {
			fmt.Fprintf(&sb, " %d", c)
		}
		sb.WriteByte('\n')
	}
	if err := os.WriteFile(out, []byte(sb.String()), 0o644); err != nil {
		t.Fatal(err)
	}
}

func BenchmarkChunker(b *testing.B) {
	data := genBytes(0, 64<<20)
	c := New(Default)
	b.SetBytes(int64(len(data)))
	b.ResetTimer()
	for range b.N {
		c.Reset()
		for buf := data; ; {
			n, _ := c.Next(buf)
			if n < 0 {
				break
			}
			buf = buf[n:]
		}
	}
}
