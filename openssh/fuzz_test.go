package openssh

import (
	"testing"
)

func FuzzParsePublicKey(f *testing.F) {
	k := generateTestKeys()
	f.Add(ed25519Wire(k.edPub))
	f.Add(rsaWire(&k.rsaPriv.PublicKey))
	f.Add(ecdsaWire(&k.ecPriv.PublicKey))
	f.Add([]byte{})
	f.Add([]byte{0x00, 0x00, 0x00, 0x04})

	f.Fuzz(func(t *testing.T, data []byte) {
		key, err := ParsePublicKey(data)
		if err != nil {
			return
		}
		// Any successfully parsed key must re-marshal to identical bytes and
		// survive a second parse without panicking.
		wire := key.Marshal()
		key2, err := ParsePublicKey(wire)
		if err != nil {
			t.Fatalf("reparse failed: %v", err)
		}
		if string(key2.Marshal()) != string(wire) {
			t.Fatal("marshalling not stable")
		}
	})
}

func FuzzParseCertificate(f *testing.F) {
	k := generateTestKeys()
	valid := buildCertificate(k.edPub, k.caEdPriv,
		[][2]string{{"source-address", "10.0.0.0/8"}},
		[][2]string{{"permit-pty", ""}}, 1, CertUser)
	f.Add(valid)
	f.Add([]byte{})
	f.Add(make([]byte, 64))

	f.Fuzz(func(t *testing.T, data []byte) {
		cert, err := ParseCertificate(data)
		if err != nil {
			return
		}
		if cert.CertType != CertUser && cert.CertType != CertHost {
			t.Fatal("invalid cert type accepted")
		}
		// Verify must never panic; it either succeeds or returns an error.
		_ = cert.Verify()
		if cert.Signature == nil || cert.SignatureKey == nil {
			t.Fatal("parsed certificate missing signature fields")
		}
	})
}

func FuzzParsePrivateKey(f *testing.F) {
	k := generateTestKeys()
	f.Add(buildPrivateKey(k.edPriv, "fuzz"))
	f.Add([]byte(authMagic))
	f.Add([]byte{})

	f.Fuzz(func(t *testing.T, data []byte) {
		pk, err := ParsePrivateKey(data)
		if err != nil {
			return
		}
		if pk.Type == "" || pk.PublicKey == nil {
			t.Fatal("parsed private key missing fields")
		}
		if _, err := ParsePrivateKey(pk.Marshal()); err != nil {
			t.Fatalf("private key reparse failed: %v", err)
		}
	})
}

func FuzzParseSignature(f *testing.F) {
	k := generateTestKeys()
	f.Add(signEd25519(k.caEdPriv, []byte("message")))
	f.Add([]byte{})

	f.Fuzz(func(t *testing.T, data []byte) {
		sig, err := ParseSignature(data)
		if err != nil {
			return
		}
		if sig.Type == "" {
			t.Fatal("empty signature type accepted")
		}
		if _, err := ParseSignature(sig.Marshal()); err != nil {
			t.Fatalf("signature reparse failed: %v", err)
		}
	})
}
