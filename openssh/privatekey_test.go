package openssh

import (
	"bytes"
	"encoding/pem"
	"errors"
	"testing"
)

func TestPrivateKeyRoundTrip(t *testing.T) {
	k := generateTestKeys()
	raw := buildPrivateKey(k.edPriv, "worker-1")

	pk, err := ParsePrivateKey(raw)
	if err != nil {
		t.Fatalf("ParsePrivateKey: %v", err)
	}
	if pk.Type != KeyEd25519 || pk.Comment != "worker-1" {
		t.Fatal("private key header fields mismatch")
	}
	if !bytes.Equal(pk.Marshal(), raw) {
		t.Fatal("private key round trip mismatch")
	}

	pemBlock := pem.EncodeToMemory(&pem.Block{Type: "OPENSSH PRIVATE KEY", Bytes: raw})
	pk2, err := ParsePrivateKeyPEM(pemBlock)
	if err != nil {
		t.Fatalf("ParsePrivateKeyPEM: %v", err)
	}
	if pk2.Type != KeyEd25519 {
		t.Fatal("pem parse mismatch")
	}
}

func TestPrivateKeyCheckintAndPadding(t *testing.T) {
	k := generateTestKeys()
	raw := buildPrivateKey(k.edPriv, "")

	outer := newReader(raw)
	_ = outer.byteN(len(authMagic))
	_ = outer.string()
	_ = outer.string()
	_ = outer.string()
	_ = outer.u32()
	_ = outer.string()
	privLenPos := outer.pos
	sectionStart := privLenPos + 4

	bad := append([]byte(nil), raw...)
	bad[sectionStart+4] ^= 0xFF
	if _, err := ParsePrivateKey(bad); !errors.Is(err, ErrCheckintMismatch) {
		t.Fatalf("expected ErrCheckintMismatch, got %v", err)
	}

	bad = append([]byte(nil), raw...)
	bad[len(bad)-1] = 0x09
	if _, err := ParsePrivateKey(bad); !errors.Is(err, ErrBadPadding) {
		t.Fatalf("expected ErrBadPadding, got %v", err)
	}

	if _, err := ParsePrivateKey(raw[:len(raw)-1]); err == nil {
		t.Fatal("accepted unaligned private section")
	}

	// Add a stray byte after the complete container.
	trailing := append(append([]byte(nil), raw...), 0x00)
	if _, err := ParsePrivateKey(trailing); !errors.Is(err, ErrTrailingBytes) {
		t.Fatalf("expected ErrTrailingBytes, got %v", err)
	}
}

func TestPrivateKeyEmbeddedPublicKeyMismatch(t *testing.T) {
	k := generateTestKeys()
	raw := buildPrivateKey(k.edPriv, "")

	// Flip a byte of the embedded public key inside the private section.
	outer := newReader(raw)
	_ = outer.byteN(len(authMagic))
	_ = outer.string()
	_ = outer.string()
	_ = outer.string()
	_ = outer.u32()
	pubBlobLenPos := outer.pos
	pubBlobLen := int(newReader(raw[pubBlobLenPos:]).u32())
	_ = pubBlobLen

	bad := append([]byte(nil), raw...)
	// Locate private-section start, then checkint(8)+typelen(4)+type(11)+keylen(4).
	privStart := pubBlobLenPos + 4 + pubBlobLen + 4
	offset := privStart + 8 + 4 + len(KeyEd25519) + 4
	bad[offset] ^= 0x01
	if _, err := ParsePrivateKey(bad); !errors.Is(err, ErrKeyTypeMismatch) {
		t.Fatalf("expected ErrKeyTypeMismatch, got %v", err)
	}
}

func TestEncryptedPrivateKeyRejected(t *testing.T) {
	k := generateTestKeys()

	var b builder
	b.raw([]byte(authMagic))
	b.str("aes256-gcm@openssh.com")
	b.str("bcrypt")
	b.bytes(make([]byte, 16))
	b.u32(1)
	b.raw(strBytes(ed25519Wire(k.edPub)))
	b.raw(strBytes(make([]byte, 64)))

	if _, err := ParsePrivateKey(b.buf); !errors.Is(err, ErrEncryptedKey) {
		t.Fatalf("expected ErrEncryptedKey, got %v", err)
	}
}

func TestBadPEMRejected(t *testing.T) {
	if _, err := ParsePrivateKeyPEM([]byte("-----BEGIN RSA PRIVATE KEY-----\n")); !errors.Is(err, ErrBadPEM) {
		t.Fatalf("expected ErrBadPEM, got %v", err)
	}
	if _, err := ParsePrivateKey([]byte("not an openssh key")); err == nil {
		t.Fatal("accepted garbage private key")
	}
}
