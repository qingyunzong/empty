package rmcp_test

import (
	"crypto/hmac"
	"crypto/sha256"
	"testing"

	"prescreen.local/ps-0ba8249898/rmcp"
)

// TestHMACSessionIntegration mirrors how a Go management service would use the
// package after RAKP negotiation: the Builder signs the exact integrity-covered
// range with the session key, and the parser exposes that same range plus the
// truncated tag for verification.
func TestHMACSessionIntegration(t *testing.T) {
	sessionKey := []byte("0123456789abcdef-sik")
	ciphertext := make([]byte, 32) // AES-CBC block-aligned region
	for i := range ciphertext {
		ciphertext[i] = byte(0x80 + i)
	}

	signer := func(covered []byte) ([]byte, error) {
		mac := hmac.New(sha256.New, sessionKey)
		mac.Write(covered)
		return mac.Sum(nil)[:12], nil // HMAC-SHA256-128 style truncation
	}

	raw, err := (&rmcp.Builder{
		Sequence:       0xff,
		PayloadType:    rmcp.PayloadIPMI,
		Encrypted:      true,
		Authenticated:  true,
		SessionID:      0xdeadbeef,
		SequenceNumber: 42,
		Body:           ciphertext,
		Signer:         signer,
	}).Build(rmcp.WithIntegrityTagLength(12), rmcp.WithConfidentialityBlockSize(16))
	if err != nil {
		t.Fatalf("Build: %v", err)
	}

	pkt, err := rmcp.ParseDatagram(raw,
		rmcp.WithIntegrityTagLength(12),
		rmcp.WithConfidentialityBlockSize(16))
	if err != nil {
		t.Fatalf("Parse: %v", err)
	}

	mac := hmac.New(sha256.New, sessionKey)
	mac.Write(pkt.IntegrityCovered())
	expectedTag := mac.Sum(nil)[:12]
	if !hmac.Equal(expectedTag, pkt.Security.IntegrityData) {
		t.Fatal("integrity tag verification failed: signer and verifier covered ranges differ")
	}
	if !hmac.Equal(expectedTag, raw[len(raw)-12:]) {
		t.Fatal("tag is not the trailing 12 bytes")
	}

	// Tamper with one covered byte (session sequence) -> verification fails.
	tampered := append([]byte(nil), raw...)
	tampered[13] ^= 0x01 // Session Sequence low byte
	tpkt, err := rmcp.ParseDatagram(tampered,
		rmcp.WithIntegrityTagLength(12),
		rmcp.WithConfidentialityBlockSize(16))
	if err != nil {
		t.Fatalf("tampered packet should still be structurally valid: %v", err)
	}
	mac.Reset()
	mac.Write(tpkt.IntegrityCovered())
	if hmac.Equal(mac.Sum(nil)[:12], tpkt.Security.IntegrityData) {
		t.Fatal("tampered packet unexpectedly passed HMAC verification")
	}
}
