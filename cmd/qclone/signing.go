package main

import (
	"crypto/rand"
	"fmt"
	"os"
	"slices"
	"time"

	"qclone/internal/sign"
)

// startSigner runs qclone-sign, which asks for Touch ID once.
func startSigner() (sign.Signer, error) {
	path, err := sign.FindHelper()
	if err != nil {
		return nil, fmt.Errorf("%s isn't beside qclone or on PATH (make build makes it)", sign.HelperName)
	}
	return sign.StartHelper(path)
}

// benchSigning measures how fast the Secure Enclave signs, through the same
// helper and pipe a copy uses (spec v6.2 5.11.7): one Touch ID, then n
// signatures of random 64-byte messages, each checked. It prints numbers
// only.
func benchSigning(n int) int {
	t0 := time.Now()
	s, err := startSigner()
	if err != nil {
		fmt.Fprintf(os.Stderr, "qclone: %v\n", err)
		return 1
	}
	defer s.Close()
	fmt.Printf("sign-bench: key-id %x; Touch ID and start took %s\n", s.KeyID(), time.Since(t0).Round(time.Millisecond))
	msg := make([]byte, 64)
	var lat []time.Duration
	start := time.Now()
	for i := 0; i < n; i++ {
		rand.Read(msg)
		a := time.Now()
		sig, err := s.Sign(msg)
		if err != nil {
			fmt.Fprintf(os.Stderr, "qclone: signature %d: %v\n", i+1, err)
			return 1
		}
		lat = append(lat, time.Since(a))
		if !sign.Verify(s.Public(), msg, sig) {
			fmt.Fprintf(os.Stderr, "qclone: signature %d doesn't verify\n", i+1)
			return 1
		}
	}
	el := time.Since(start)
	slices.Sort(lat)
	pct := func(p float64) time.Duration { return lat[int(p*float64(len(lat)-1))].Round(10 * time.Microsecond) }
	fmt.Printf("sign-bench: %d signatures in %s: %.1f a second; each min %s, median %s, p90 %s, p99 %s, max %s; all verified\n",
		n, el.Round(time.Millisecond), float64(n)/el.Seconds(), pct(0), pct(0.5), pct(0.9), pct(0.99), pct(1))
	return 0
}
