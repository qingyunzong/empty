package openssh

import (
	"testing"
)

func BenchmarkParseCertificate(b *testing.B) {
	k := generateTestKeys()
	wire := buildCertificate(k.edPub, k.caEdPriv,
		[][2]string{{"source-address", "10.0.0.0/8"}},
		[][2]string{
			{"permit-agent-forwarding", ""},
			{"permit-pty", ""},
		}, 12345, CertUser)

	b.ReportAllocs()
	b.SetBytes(int64(len(wire)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		cert, err := ParseCertificate(wire)
		if err != nil {
			b.Fatal(err)
		}
		if cert.Serial != 12345 {
			b.Fatal("serial mismatch")
		}
	}
}

func BenchmarkParseAndVerifyCertificate(b *testing.B) {
	k := generateTestKeys()
	wire := buildCertificate(k.edPub, k.caEdPriv, nil,
		[][2]string{{"permit-pty", ""}}, 1, CertUser)

	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		cert, err := ParseCertificate(wire)
		if err != nil {
			b.Fatal(err)
		}
		if err := cert.Verify(); err != nil {
			b.Fatal(err)
		}
	}
}

func BenchmarkParsePrivateKey(b *testing.B) {
	k := generateTestKeys()
	raw := buildPrivateKey(k.edPriv, "bench")

	b.ReportAllocs()
	b.SetBytes(int64(len(raw)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := ParsePrivateKey(raw); err != nil {
			b.Fatal(err)
		}
	}
}

func BenchmarkParsePublicKey(b *testing.B) {
	k := generateTestKeys()
	wire := rsaWire(&k.rsaPriv.PublicKey)

	b.ReportAllocs()
	b.SetBytes(int64(len(wire)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := ParsePublicKey(wire); err != nil {
			b.Fatal(err)
		}
	}
}
