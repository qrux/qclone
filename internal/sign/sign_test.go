package sign

import (
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"testing"
)

func TestSoftwareSignsAndVerifies(t *testing.T) {
	s, err := Software()
	if err != nil {
		t.Fatal(err)
	}
	msg := []byte("sha256 || blake3, 64 bytes of it in real use...................")
	sig, err := s.Sign(msg)
	if err != nil || len(sig) != 64 {
		t.Fatalf("%d bytes, %v", len(sig), err)
	}
	if !Verify(s.Public(), msg, sig) {
		t.Fatal("doesn't verify")
	}
	msg[0] ^= 1
	if Verify(s.Public(), msg, sig) {
		t.Fatal("verifies a changed message")
	}
	if len(s.KeyID()) != 32 {
		t.Fatal("key-id isn't 32 bytes")
	}
}

// The Swift helper, built into a temporary folder and run with a software
// key (no enclave, no Touch ID): its key and signatures are what Go expects.
func TestHelperProtocol(t *testing.T) {
	if runtime.GOOS != "darwin" {
		t.Skip("macOS only")
	}
	swiftc, err := exec.LookPath("swiftc")
	if err != nil {
		t.Skip("no swiftc")
	}
	src, _ := filepath.Abs("../../cmd/qclone-sign/main.swift")
	bin := filepath.Join(t.TempDir(), HelperName)
	if out, err := exec.Command(swiftc, "-O", "-o", bin, src).CombinedOutput(); err != nil {
		t.Fatalf("swiftc: %v\n%s", err, out)
	}
	s, err := StartHelper(bin, "QCLONE_SIGN_SOFTWARE=1", "QCLONE_SIGN_KEY="+filepath.Join(t.TempDir(), "unused"))
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()
	for i := 0; i < 20; i++ {
		msg := make([]byte, 64)
		msg[i] = byte(i + 1)
		sig, err := s.Sign(msg)
		if err != nil {
			t.Fatal(err)
		}
		if !Verify(s.Public(), msg, sig) {
			t.Fatalf("signature %d from the helper doesn't verify in Go", i)
		}
	}
	if err := s.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}
	if _, err := s.Sign([]byte{1}); err == nil {
		t.Fatal("signed after Close")
	}
	if _, err := os.Stat(filepath.Join(t.TempDir(), "unused")); err == nil {
		t.Fatal("software mode wrote a key file")
	}
}
