package revfs

import (
	"crypto/sha256"
	"os"
	"path/filepath"
	"testing"
	"time"

	"qclone/internal/blake3"
	"qclone/internal/xattr"
)

func sample(t *testing.T) (string, *Record) {
	t.Helper()
	p := filepath.Join(t.TempDir(), "f")
	data := []byte("the quick brown fox")
	os.WriteFile(p, data, 0o644)
	salt, err := NewSalt()
	if err != nil {
		t.Fatal(err)
	}
	h := NewHasher(salt)
	h.Write(data[:5])
	h.Write(data[5:])
	mt := time.Date(2026, 10, 14, 10, 2, 40, 123456789, time.UTC)
	r := h.Record(mt)
	r.KeyID = make([]byte, 32)
	r.KeyID[0] = 0xab
	r.Sig = make([]byte, 64)
	r.Sig[63] = 0x01
	return p, r
}

func TestHashesAreSalted(t *testing.T) {
	_, r := sample(t)
	in := append(r.Salt[:], []byte("the quick brown fox")...)
	if sha256.Sum256(in) != r.SHA256 {
		t.Error("sha256 isn't SHA-256(salt || data)")
	}
	if blake3.Sum256(in) != r.BLAKE3 {
		t.Error("blake3 isn't BLAKE3(salt || data)")
	}
	if r.Size != 19 {
		t.Errorf("size %d", r.Size)
	}
}

func TestWriteRead(t *testing.T) {
	p, r := sample(t)
	if err := Write(p, r); err != nil {
		t.Fatal(err)
	}
	got, err := Read(p)
	if err != nil || got == nil {
		t.Fatalf("read: %v %v", got, err)
	}
	if !got.Equal(r) {
		t.Fatalf("got %v, want %v", got, r)
	}
	// The encoding, field by field.
	want := map[string]string{
		"v":     "1",
		"size":  "19",
		"mtime": "2026-10-14T10:02:40.123456789Z",
		"keyid": "ab00000000000000000000000000000000000000000000000000000000000000",
	}
	for k, v := range want {
		b, _ := xattr.Get(p, Prefix+k)
		if string(b) != v {
			t.Errorf("%s = %q, want %q", k, b, v)
		}
	}
	for _, k := range []string{"salt", "sha256", "blake3"} {
		if b, _ := xattr.Get(p, Prefix+k); len(b) != 64 {
			t.Errorf("%s is %d characters, want 64", k, len(b))
		}
	}
	if b, _ := xattr.Get(p, Prefix+"sig"); len(b) != 128 {
		t.Errorf("sig is %d characters, want 128", len(b))
	}
	// Unsigned, written over a signed one: keyid and sig go.
	r.KeyID, r.Sig = nil, nil
	if err := Write(p, r); err != nil {
		t.Fatal(err)
	}
	if got, _ := Read(p); got == nil || got.Signed() {
		t.Fatalf("unsigned: %v", got)
	}
	if _, err := xattr.Get(p, Prefix+"sig"); !xattr.IsMissing(err) {
		t.Error("sig left behind")
	}
}

// No v, or a v this code doesn't know, or a damaged field: no record.
func TestCommitMarker(t *testing.T) {
	p, r := sample(t)
	Write(p, r)
	xattr.Remove(p, Prefix+"v")
	if got, _ := Read(p); got != nil {
		t.Error("read a record with no v")
	}
	xattr.Set(p, Prefix+"v", []byte("2"))
	if got, _ := Read(p); got != nil {
		t.Error("read a record with v 2")
	}
	Write(p, r)
	xattr.Set(p, Prefix+"salt", []byte("not hex"))
	if got, _ := Read(p); got != nil {
		t.Error("read a record with a damaged salt")
	}
	Write(p, r)
	xattr.Set(p, Prefix+"sha256", []byte("ABCDEF0000000000000000000000000000000000000000000000000000000000"))
	if got, _ := Read(p); got != nil {
		t.Error("read uppercase hex")
	}
	q := filepath.Join(t.TempDir(), "none")
	os.WriteFile(q, nil, 0o644)
	if got, err := Read(q); got != nil || err != nil {
		t.Errorf("a file with no record: %v %v", got, err)
	}
}

func TestFresh(t *testing.T) {
	mt := time.Date(2026, 10, 14, 10, 2, 40, 723456789, time.UTC)
	r := &Record{Size: 10, MTime: mt}
	cases := []struct {
		size  int64
		mtime time.Time
		res   time.Duration
		want  bool
	}{
		{10, mt, time.Nanosecond, true},
		{11, mt, time.Nanosecond, false},
		{10, mt.Add(time.Nanosecond), time.Nanosecond, false},
		{10, mt.Truncate(time.Second), time.Nanosecond, false}, // APFS keeps nanoseconds
		{10, mt.Truncate(time.Second), time.Second, true},      // HFS+ dropping the fraction
		{10, mt.Round(time.Second), time.Second, true},         // or rounding it
		{10, mt.Add(2 * time.Second).Truncate(time.Second), time.Second, false},
		{10, mt.Add(-500 * time.Millisecond), time.Second, false},
	}
	for i, c := range cases {
		if got := r.Fresh(c.size, c.mtime, c.res); got != c.want {
			t.Errorf("case %d: Fresh = %v, want %v", i, got, c.want)
		}
	}
}

func TestResolutionHere(t *testing.T) {
	// The test runs on APFS (or a Linux file system); either way it's known.
	if r := Resolution(t.TempDir()); r <= 0 {
		t.Errorf("resolution %v", r)
	}
}
