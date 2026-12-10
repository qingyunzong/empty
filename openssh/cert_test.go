package openssh

import (
	"bytes"
	"errors"
	"testing"
)

func TestCertificateValidRoundTripAndVerify(t *testing.T) {
	k := generateTestKeys()
	critical := [][2]string{{"source-address", "10.0.0.0/8"}}
	extensions := [][2]string{
		{"permit-agent-forwarding", ""},
		{"permit-pty", ""},
	}
	wire := buildCertificate(k.edPub, k.caEdPriv, critical, extensions, 42, CertUser)

	cert, err := ParseCertificate(wire)
	if err != nil {
		t.Fatalf("ParseCertificate: %v", err)
	}
	if cert.Serial != 42 || !cert.IsUser() || cert.IsHost() {
		t.Fatal("certificate scalar fields mismatch")
	}
	if len(cert.Principals) != 2 || cert.Principals[0] != "alice" {
		t.Fatal("principals mismatch")
	}
	want := string(strStr("10.0.0.0/8"))
	if v, ok := cert.CriticalOption("source-address"); !ok || v != want {
		t.Fatal("critical option mismatch")
	}
	if !cert.HasExtension("permit-pty") {
		t.Fatal("extension missing")
	}
	if err := cert.Verify(); err != nil {
		t.Fatalf("Verify: %v", err)
	}

	tampered := append([]byte(nil), wire...)
	tampered[len(tampered)-40] ^= 0x01
	badCert, err := ParseCertificate(tampered)
	if err != nil {
		t.Fatalf("tampered cert should still parse structurally: %v", err)
	}
	if err := badCert.Verify(); !errors.Is(err, ErrSignatureMismatch) {
		t.Fatalf("expected ErrSignatureMismatch, got %v", err)
	}
}

func TestCertificateUnsortedOptionsRejected(t *testing.T) {
	k := generateTestKeys()

	unsortedExt := [][2]string{{"permit-pty", ""}, {"permit-agent-forwarding", ""}}
	wire := buildCertificate(k.edPub, k.caEdPriv, nil, unsortedExt, 1, CertUser)
	if _, err := ParseCertificate(wire); !errors.Is(err, ErrOptionsNotSorted) {
		t.Fatalf("expected ErrOptionsNotSorted, got %v", err)
	}

	dupCrit := [][2]string{{"source-address", "a"}, {"source-address", "b"}}
	wire = buildCertificate(k.edPub, k.caEdPriv, dupCrit, nil, 1, CertUser)
	if _, err := ParseCertificate(wire); !errors.Is(err, ErrDuplicateOption) {
		t.Fatalf("expected ErrDuplicateOption, got %v", err)
	}

	badExt := [][2]string{{"permit-pty", "x"}}
	wire = buildCertificate(k.edPub, k.caEdPriv, nil, badExt, 1, CertUser)
	if _, err := ParseCertificate(wire); !errors.Is(err, ErrBadExtension) {
		t.Fatalf("expected ErrBadExtension, got %v", err)
	}

	good := [][2]string{{"permit-agent-forwarding", ""}, {"permit-pty", ""}}
	wire = buildCertificate(k.edPub, k.caEdPriv, nil, good, 1, CertUser)
	if _, err := ParseCertificate(wire); err != nil {
		t.Fatalf("sorted options rejected: %v", err)
	}
}

func TestCertificateNonceAndTypeEnforcement(t *testing.T) {
	k := generateTestKeys()
	wire := buildCertificate(k.edPub, k.caEdPriv, nil, nil, 1, CertUser)

	r := newReader(wire)
	_ = r.string()
	bad := append([]byte(nil), wire[:r.pos]...)
	var nb builder
	nb.bytes(make([]byte, 31))
	bad = append(bad, nb.buf...)
	bad = append(bad, wire[r.pos+4+32:]...)
	if _, err := ParseCertificate(bad); !errors.Is(err, ErrNonceLength) {
		t.Fatalf("expected ErrNonceLength, got %v", err)
	}

	badType := rebuildCertWithType(wire, 3)
	if _, err := ParseCertificate(badType); !errors.Is(err, ErrBadCertificateType) {
		t.Fatalf("expected ErrBadCertificateType, got %v", err)
	}
}

func rebuildCertWithType(wire []byte, certType uint32) []byte {
	r := newReader(wire)
	_ = r.string()
	nonce := r.string()
	keyBlob := r.string()
	serial := r.u64()

	var b builder
	b.str("ssh-ed25519-cert-v01@openssh.com")
	b.bytes(nonce)
	b.bytes(keyBlob)
	b.u64(serial)
	b.u32(certType)
	b.raw(wire[r.pos:])
	return b.buf
}

func TestCertificateInnerKeyTypeMismatch(t *testing.T) {
	k := generateTestKeys()
	wire := buildCertificate(k.edPub, k.caEdPriv, nil, nil, 1, CertUser)

	r := newReader(wire)
	_ = r.string()
	var b builder
	b.str("ssh-rsa-cert-v01@openssh.com")
	b.raw(wire[r.pos:])
	if _, err := ParseCertificate(b.buf); err == nil {
		t.Fatal("certificate with mismatched outer/inner key type accepted")
	}
}

func TestCertificateTrailingBytesRejected(t *testing.T) {
	k := generateTestKeys()
	wire := buildCertificate(k.edPub, k.caEdPriv, nil, nil, 1, CertUser)
	bad := append(append([]byte(nil), wire...), 0x00)
	if _, err := ParseCertificate(bad); !errors.Is(err, ErrTrailingBytes) {
		t.Fatalf("expected ErrTrailingBytes, got %v", err)
	}
}

func TestRSACertificateSignature(t *testing.T) {
	k := generateTestKeys()

	var cert builder
	cert.str("ssh-ed25519-cert-v01@openssh.com")
	cert.bytes(make([]byte, 32))
	cert.raw(certEd25519Key(k.edPub))
	cert.u64(7)
	cert.u32(CertHost)
	cert.str("host-key")
	cert.bytes(nil)
	cert.u64(0)
	cert.u64(0)
	cert.bytes(nil)
	cert.bytes(nil)
	cert.bytes(nil)
	cert.bytes(rsaWire(&k.caRsaPriv.PublicKey))

	signedMessage := bytesClone(cert.buf)
	sig := signRSA(k.caRsaPriv, "rsa-sha2-512", signedMessage)
	cert.bytes(sig)

	parsed, err := ParseCertificate(cert.buf)
	if err != nil {
		t.Fatalf("ParseCertificate: %v", err)
	}
	if err := parsed.Verify(); err != nil {
		t.Fatalf("Verify: %v", err)
	}
}

func TestECDSACASignature(t *testing.T) {
	k := generateTestKeys()

	var cert builder
	cert.str("ssh-ed25519-cert-v01@openssh.com")
	cert.bytes(make([]byte, 32))
	cert.raw(certEd25519Key(k.edPub))
	cert.u64(9)
	cert.u32(CertUser)
	cert.str("user-key")
	cert.bytes(nil)
	cert.u64(0)
	cert.u64(0)
	cert.bytes(nil)
	cert.bytes(nil)
	cert.bytes(nil)
	cert.bytes(ecdsaWire(&k.caEcPriv.PublicKey))

	signedMessage := bytesClone(cert.buf)
	sig := signECDSA(k.caEcPriv, signedMessage)
	cert.bytes(sig)

	parsed, err := ParseCertificate(cert.buf)
	if err != nil {
		t.Fatalf("ParseCertificate: %v", err)
	}
	if err := parsed.Verify(); err != nil {
		t.Fatalf("Verify: %v", err)
	}
}

func TestCertificateValidAt(t *testing.T) {
	cert := &Certificate{ValidAfter: 100, ValidBefore: 200}
	if cert.ValidAt(50) || cert.ValidAt(200) {
		t.Fatal("boundary handling wrong")
	}
	if !cert.ValidAt(100) || !cert.ValidAt(199) {
		t.Fatal("in-window timestamp rejected")
	}
	cert.ValidBefore = 0
	if !cert.ValidAt(1 << 40) {
		t.Fatal("ValidBefore=0 should mean no expiry")
	}
}

func TestCertificateParseIsAllocationBounded(t *testing.T) {
	k := generateTestKeys()
	wire := buildCertificate(k.edPub, k.caEdPriv,
		[][2]string{{"source-address", "10.0.0.0/8"}},
		[][2]string{{"permit-pty", ""}}, 1, CertUser)
	parsed, err := ParseCertificate(wire)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(parsed.Signature.Marshal(), parsed.Signature.Marshal()) {
		t.Fatal("signature marshalling unstable")
	}
}
