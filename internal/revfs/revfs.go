// Package revfs is the hash record qclone (and qfrag) keep on a file, in
// extended attributes under user.qrux.revfs., one per field:
//
//	user.qrux.revfs.v       the format version, a plain number: 1
//	user.qrux.revfs.salt    32 random bytes, new for each file, in hex
//	user.qrux.revfs.sha256  SHA-256(salt || data), in hex
//	user.qrux.revfs.blake3  BLAKE3(salt || data), in hex
//	user.qrux.revfs.keyid   SHA-256 of the signing key's public half, in hex
//	user.qrux.revfs.sig     ECDSA P-256 signature of sha256 || blake3, in hex
//	user.qrux.revfs.size    the file's size when it was hashed, decimal bytes
//	user.qrux.revfs.mtime   its modification time then, ISO 8601, UTC, nanoseconds
//
// Hex is lowercase. v is the commit marker: a record is written by removing
// v, writing the rest, then writing v, and read only when v is there with a
// version this code knows, so a crash partway leaves the old record or none,
// never a new salt beside an old hash. keyid and sig are both there or both
// left out (no signing key). size and mtime name the version of the file the
// record describes: a record whose size or time doesn't match the file as it
// is now counts as absent.
package revfs

import (
	"bytes"
	"crypto/rand"
	"crypto/sha256"
	"encoding/hex"
	"fmt"
	"hash"
	"strconv"
	"strings"
	"time"

	"qclone/internal/blake3"
	"qclone/internal/xattr"
)

// Prefix starts every name. Linux lets ordinary users write only user.
// names, and macOS takes any, so one prefix works on both.
const Prefix = "user.qrux.revfs."

// Version is the record format this code reads and writes.
const Version = 1

const (
	nameV      = Prefix + "v"
	nameSalt   = Prefix + "salt"
	nameSHA256 = Prefix + "sha256"
	nameBLAKE3 = Prefix + "blake3"
	nameKeyID  = Prefix + "keyid"
	nameSig    = Prefix + "sig"
	nameSize   = Prefix + "size"
	nameMTime  = Prefix + "mtime"
)

// Ours says whether an attribute name belongs to the record.
func Ours(name string) bool { return strings.HasPrefix(name, Prefix) }

// Record is one file's hashes.
type Record struct {
	Salt   [32]byte
	SHA256 [32]byte
	BLAKE3 [32]byte
	KeyID  []byte // 32 bytes, or nil when not signed
	Sig    []byte // the signature, or nil when not signed
	Size   int64
	MTime  time.Time // full nanoseconds
}

// Signed: it carries a key-id and a signature.
func (r *Record) Signed() bool { return len(r.KeyID) > 0 && len(r.Sig) > 0 }

// Message is what the signature signs: sha256 || blake3.
func (r *Record) Message() []byte {
	m := make([]byte, 0, 64)
	m = append(m, r.SHA256[:]...)
	return append(m, r.BLAKE3[:]...)
}

// SameHash: the same salt and the same hashes, so the same data.
func (r *Record) SameHash(o *Record) bool {
	return r.Salt == o.Salt && r.SHA256 == o.SHA256 && r.BLAKE3 == o.BLAKE3
}

// FormatTime is ISO 8601 in UTC with all nine digits of nanoseconds:
// 2026-10-14T10:02:40.123456789Z.
func FormatTime(t time.Time) string { return t.UTC().Format("2006-01-02T15:04:05.000000000Z") }

// ParseTime reads FormatTime's form (and any RFC 3339 time).
func ParseTime(s string) (time.Time, error) { return time.Parse(time.RFC3339Nano, s) }

// Read returns path's record, or nil when it has none: no v, a v this code
// doesn't know, or a field missing or malformed (skipped, never misread).
func Read(path string) (*Record, error) {
	v, err := xattr.Get(path, nameV)
	if err != nil {
		if xattr.IsMissing(err) || err == xattr.ErrNotSupported {
			return nil, nil
		}
		return nil, err
	}
	if strings.TrimSpace(string(v)) != strconv.Itoa(Version) {
		return nil, nil
	}
	get := func(name string) string {
		b, err := xattr.Get(path, name)
		if err != nil {
			return ""
		}
		return string(b)
	}
	var r Record
	if !hex32(get(nameSalt), &r.Salt) || !hex32(get(nameSHA256), &r.SHA256) || !hex32(get(nameBLAKE3), &r.BLAKE3) {
		return nil, nil
	}
	size, err := strconv.ParseInt(get(nameSize), 10, 64)
	if err != nil || size < 0 {
		return nil, nil
	}
	r.Size = size
	if r.MTime, err = ParseTime(get(nameMTime)); err != nil {
		return nil, nil
	}
	keyID, sig := get(nameKeyID), get(nameSig)
	if k, err := hex.DecodeString(keyID); err == nil && len(k) == 32 {
		if s, err := hex.DecodeString(sig); err == nil && len(s) > 0 && sig == strings.ToLower(sig) {
			r.KeyID, r.Sig = k, s
		}
	}
	return &r, nil
}

func hex32(s string, out *[32]byte) bool {
	if len(s) != 64 || s != strings.ToLower(s) {
		return false
	}
	b, err := hex.DecodeString(s)
	if err != nil {
		return false
	}
	copy(out[:], b)
	return true
}

// Write puts r on path: v off first, then the fields, then v, so a crash
// leaves the old record or none. A record without a key leaves keyid and sig
// off (removing any from an older record).
func Write(path string, r *Record) error {
	if err := xattr.Remove(path, nameV); err != nil {
		return err
	}
	set := func(name, value string) error { return xattr.Set(path, name, []byte(value)) }
	fields := [][2]string{
		{nameSalt, hex.EncodeToString(r.Salt[:])},
		{nameSHA256, hex.EncodeToString(r.SHA256[:])},
		{nameBLAKE3, hex.EncodeToString(r.BLAKE3[:])},
		{nameSize, strconv.FormatInt(r.Size, 10)},
		{nameMTime, FormatTime(r.MTime)},
	}
	if r.Signed() {
		fields = append(fields, [2]string{nameKeyID, hex.EncodeToString(r.KeyID)}, [2]string{nameSig, hex.EncodeToString(r.Sig)})
	} else {
		for _, n := range []string{nameKeyID, nameSig} {
			if err := xattr.Remove(path, n); err != nil {
				return err
			}
		}
	}
	for _, f := range fields {
		if err := set(f[0], f[1]); err != nil {
			return err
		}
	}
	return set(nameV, strconv.Itoa(Version))
}

// Equal: the same record field for field, so writing r over o changes nothing.
func (r *Record) Equal(o *Record) bool {
	return r.SameHash(o) && r.Size == o.Size && r.MTime.Equal(o.MTime) &&
		bytes.Equal(r.KeyID, o.KeyID) && bytes.Equal(r.Sig, o.Sig)
}

// Fresh says whether the record describes the file as it is now: the same
// size, and the same modification time at the resolution of the file system
// it's on (res, from Resolution). The stored time always has full
// nanoseconds; on a coarser file system it's reduced before comparing, and
// both dropping the fraction and rounding to the nearest unit count, since
// which one a file system does is a measurement (HFS+: see make mtime-probe).
func (r *Record) Fresh(size int64, mtime time.Time, res time.Duration) bool {
	if r.Size != size {
		return false
	}
	if mtime.Equal(r.MTime) {
		return true
	}
	if res <= time.Nanosecond {
		return false
	}
	return mtime.Equal(r.MTime.Truncate(res)) || mtime.Equal(r.MTime.Round(res))
}

// NewSalt is 32 random bytes.
func NewSalt() (s [32]byte, err error) {
	_, err = rand.Read(s[:])
	return
}

// Hasher computes SHA-256(salt || data) and BLAKE3(salt || data) together.
type Hasher struct {
	salt [32]byte
	sha  hash.Hash
	b3   *blake3.Hasher
	n    int64
}

// NewHasher starts both hashes with salt.
func NewHasher(salt [32]byte) *Hasher {
	h := &Hasher{salt: salt, sha: sha256.New(), b3: blake3.New()}
	h.sha.Write(salt[:])
	h.b3.Write(salt[:])
	return h
}

// Write adds data to both hashes.
func (h *Hasher) Write(b []byte) (int, error) {
	h.sha.Write(b)
	h.b3.Write(b)
	h.n += int64(len(b))
	return len(b), nil
}

// Len is how many bytes of data have been hashed (not counting the salt).
func (h *Hasher) Len() int64 { return h.n }

// Record is an unsigned record of what was hashed, for a file of that size
// and modification time.
func (h *Hasher) Record(mtime time.Time) *Record {
	r := &Record{Salt: h.salt, Size: h.n, MTime: mtime}
	h.sha.Sum(r.SHA256[:0])
	h.b3.Sum(r.BLAKE3[:0])
	return r
}

// String is for tests and errors: the hashes, short.
func (r *Record) String() string {
	return fmt.Sprintf("sha256 %x.. blake3 %x.. size %d mtime %s", r.SHA256[:4], r.BLAKE3[:4], r.Size, FormatTime(r.MTime))
}
