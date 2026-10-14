// Package sign signs a file's two salted hashes with a key that lives in the
// Secure Enclave, so a record can't be forged by hashing a new file: making
// a signature that checks needs the enclave, while anyone with the public
// key can check one.
//
// The enclave is reached through qclone-sign, a small Swift program beside
// qclone (CryptoKit is the only way a command-line tool without Apple's
// entitlements can keep an enclave key). qclone starts it once per run; it
// asks for Touch ID once, then signs each message it's sent.
//
// A signature is ECDSA P-256 with SHA-256 over the message (a record's
// sha256 || blake3), stored as raw r || s, 64 bytes. The key-id is SHA-256
// of the public key in X9.63 form (04 || X || Y).
package sign

import (
	"bufio"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"math/big"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"sync"
)

// Signer signs messages with one key.
type Signer interface {
	Public() *ecdsa.PublicKey
	KeyID() []byte
	Sign(msg []byte) ([]byte, error)
	Close() error
}

// KeyID is SHA-256 of pub in X9.63 form.
func KeyID(pub *ecdsa.PublicKey) []byte {
	b, err := pub.Bytes()
	if err != nil {
		return nil
	}
	h := sha256.Sum256(b)
	return h[:]
}

// Verify checks a raw r || s signature of msg by pub.
func Verify(pub *ecdsa.PublicKey, msg, sig []byte) bool {
	if pub == nil || len(sig) != 64 {
		return false
	}
	h := sha256.Sum256(msg)
	r, s := new(big.Int).SetBytes(sig[:32]), new(big.Int).SetBytes(sig[32:])
	return ecdsa.Verify(pub, h[:], r, s)
}

// ParsePublic reads a public key in X9.63 form, in hex.
func ParsePublic(hexKey string) (*ecdsa.PublicKey, error) {
	b, err := hex.DecodeString(strings.TrimSpace(hexKey))
	if err != nil {
		return nil, err
	}
	return ecdsa.ParseUncompressedPublicKey(elliptic.P256(), b)
}

// software is a key held in memory: for tests, and never for real records.
type software struct{ k *ecdsa.PrivateKey }

// Software makes a new key in memory.
func Software() (Signer, error) {
	k, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		return nil, err
	}
	return &software{k}, nil
}

func (s *software) Public() *ecdsa.PublicKey { return &s.k.PublicKey }
func (s *software) KeyID() []byte            { return KeyID(&s.k.PublicKey) }
func (s *software) Close() error             { return nil }
func (s *software) Sign(msg []byte) ([]byte, error) {
	h := sha256.Sum256(msg)
	r, ss, err := ecdsa.Sign(rand.Reader, s.k, h[:])
	if err != nil {
		return nil, err
	}
	out := make([]byte, 64)
	r.FillBytes(out[:32])
	ss.FillBytes(out[32:])
	return out, nil
}

// HelperName is the Swift program's name.
const HelperName = "qclone-sign"

// FindHelper looks for qclone-sign beside the running program, then on PATH.
func FindHelper() (string, error) {
	if exe, err := os.Executable(); err == nil {
		if real, err := filepath.EvalSymlinks(exe); err == nil {
			exe = real
		}
		p := filepath.Join(filepath.Dir(exe), HelperName)
		if fi, err := os.Stat(p); err == nil && fi.Mode().IsRegular() {
			return p, nil
		}
	}
	return exec.LookPath(HelperName)
}

type helper struct {
	mu   sync.Mutex
	cmd  *exec.Cmd
	in   io.WriteCloser
	out  *bufio.Reader
	pub  *ecdsa.PublicKey
	id   []byte
	dead error
}

// StartHelper runs path serve, which asks for Touch ID, and returns once the
// key is ready. env is added to the program's environment.
func StartHelper(path string, env ...string) (Signer, error) {
	cmd := exec.Command(path, "serve")
	cmd.Env = append(os.Environ(), env...)
	cmd.Stderr = nil
	in, err := cmd.StdinPipe()
	if err != nil {
		return nil, err
	}
	out, err := cmd.StdoutPipe()
	if err != nil {
		return nil, err
	}
	if err := cmd.Start(); err != nil {
		return nil, err
	}
	h := &helper{cmd: cmd, in: in, out: bufio.NewReader(out)}
	line, err := h.out.ReadString('\n')
	line = strings.TrimSpace(line)
	if !strings.HasPrefix(line, "pub ") {
		h.Close()
		switch {
		case strings.HasPrefix(line, "! "):
			return nil, errors.New(strings.TrimPrefix(line, "! "))
		case err != nil:
			return nil, fmt.Errorf("%s: %v", HelperName, err)
		}
		return nil, fmt.Errorf("%s said %q", HelperName, line)
	}
	if h.pub, err = ParsePublic(strings.TrimPrefix(line, "pub ")); err != nil {
		h.Close()
		return nil, fmt.Errorf("%s's public key: %v", HelperName, err)
	}
	h.id = KeyID(h.pub)
	return h, nil
}

func (h *helper) Public() *ecdsa.PublicKey { return h.pub }
func (h *helper) KeyID() []byte            { return h.id }

// Sign sends msg and waits for its signature. Calls are taken one at a time:
// the enclave does one at a time anyway.
func (h *helper) Sign(msg []byte) ([]byte, error) {
	h.mu.Lock()
	defer h.mu.Unlock()
	if h.dead != nil {
		return nil, h.dead
	}
	if _, err := io.WriteString(h.in, hex.EncodeToString(msg)+"\n"); err != nil {
		h.dead = fmt.Errorf("%s: %v", HelperName, err)
		return nil, h.dead
	}
	line, err := h.out.ReadString('\n')
	if err != nil {
		h.dead = fmt.Errorf("%s stopped: %v", HelperName, err)
		return nil, h.dead
	}
	line = strings.TrimSpace(line)
	if !strings.HasPrefix(line, "sig ") {
		return nil, fmt.Errorf("%s: %s", HelperName, strings.TrimPrefix(line, "! "))
	}
	sig, err := hex.DecodeString(strings.TrimPrefix(line, "sig "))
	if err != nil || len(sig) != 64 {
		return nil, fmt.Errorf("%s sent a malformed signature", HelperName)
	}
	return sig, nil
}

func (h *helper) Close() error {
	h.mu.Lock()
	defer h.mu.Unlock()
	if h.cmd == nil {
		return nil
	}
	h.in.Close()
	err := h.cmd.Wait()
	h.cmd = nil
	if h.dead == nil {
		h.dead = errors.New("closed")
	}
	return err
}
