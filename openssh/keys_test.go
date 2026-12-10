package openssh

import (
	"bytes"
	"errors"
	"math/big"
	"testing"
)

func TestParseEd25519PublicKeyRoundTrip(t *testing.T) {
	k := generateTestKeys()
	wire := ed25519Wire(k.edPub)
	pub, err := ParsePublicKey(wire)
	if err != nil {
		t.Fatalf("ParsePublicKey: %v", err)
	}
	if pub.Type() != KeyEd25519 {
		t.Fatalf("type = %q", pub.Type())
	}
	if !bytes.Equal(pub.Marshal(), wire) {
		t.Fatal("wire round trip mismatch")
	}
}

func TestRSAPublicKeyRoundTrip(t *testing.T) {
	k := generateTestKeys()
	wire := rsaWire(&k.rsaPriv.PublicKey)
	pub, err := ParsePublicKey(wire)
	if err != nil {
		t.Fatalf("ParsePublicKey: %v", err)
	}
	if !bytes.Equal(pub.Marshal(), wire) {
		t.Fatal("wire round trip mismatch")
	}
}

func TestECDSAPublicKeyRoundTrip(t *testing.T) {
	k := generateTestKeys()
	wire := ecdsaWire(&k.ecPriv.PublicKey)
	pub, err := ParsePublicKey(wire)
	if err != nil {
		t.Fatalf("ParsePublicKey: %v", err)
	}
	if !bytes.Equal(pub.Marshal(), wire) {
		t.Fatal("wire round trip mismatch")
	}
}

func TestStrictMPIntRejectsRedundantZero(t *testing.T) {
	k := generateTestKeys()

	var b builder
	b.str(KeyRSA)
	badE := append([]byte{0x00}, big.NewInt(int64(k.rsaPriv.PublicKey.E)).Bytes()...)
	b.bytes(badE)
	b.mpint(k.rsaPriv.PublicKey.N)
	if _, err := ParsePublicKey(b.buf); !errors.Is(err, ErrBadMPInt) {
		t.Fatalf("expected ErrBadMPInt, got %v", err)
	}

	var neg builder
	neg.str(KeyRSA)
	neg.bytes([]byte{0x80})
	neg.bytes([]byte{0x01, 0x00})
	if _, err := ParsePublicKey(neg.buf); !errors.Is(err, ErrNegativeMPInt) {
		t.Fatalf("expected ErrNegativeMPInt, got %v", err)
	}

	// Canonical form with a necessary sign-clearing zero must still parse.
	var ok builder
	ok.str(KeyRSA)
	ok.bytes([]byte{0x00, 0x80})
	ok.bytes([]byte{0x01, 0x00})
	if _, err := ParsePublicKey(ok.buf); err != nil {
		t.Fatalf("canonical high-bit mpint rejected: %v", err)
	}
}

func TestTruncatedAndTrailingBytes(t *testing.T) {
	k := generateTestKeys()
	wire := ed25519Wire(k.edPub)

	for n := 0; n < len(wire); n++ {
		if _, err := ParsePublicKey(wire[:n]); err == nil {
			t.Fatalf("accepted truncated input at length %d", n)
		}
	}
	for n := 1; n <= 4; n++ {
		bad := append(append([]byte(nil), wire...), make([]byte, n)...)
		if _, err := ParsePublicKey(bad); !errors.Is(err, ErrTrailingBytes) {
			t.Fatalf("length+%d: expected ErrTrailingBytes, got %v", n, err)
		}
	}

	bogus := strStr(KeyEd25519)
	var tail [8]byte
	bogus = append(bogus, tail[:]...)
	if _, err := ParsePublicKey(bogus); err == nil {
		t.Fatal("accepted impossible length prefix")
	}
}

func TestCertificateTypeRejectedAsPublicKey(t *testing.T) {
	k := generateTestKeys()
	wire := buildCertificate(k.edPub, k.caEdPriv, nil, nil, 1, CertUser)
	if _, err := ParsePublicKey(wire); !errors.Is(err, ErrKeyTypeMismatch) {
		t.Fatalf("expected ErrKeyTypeMismatch, got %v", err)
	}
}
