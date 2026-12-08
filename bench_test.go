package ospfv3

import "testing"

var (
	benchErr error
	benchLSA *LSA
)

func BenchmarkDecodeLSAHeader(b *testing.B) {
	raw := mustMarshalLSA(b, routerLSATest(b))
	b.SetBytes(int64(LSAHeaderLen))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		_, benchErr = DecodeLSAHeader(raw)
	}
}

func BenchmarkValidateLSA(b *testing.B) {
	raw := mustMarshalLSA(b, routerLSATest(b))
	b.SetBytes(int64(len(raw)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		benchErr = ValidateLSA(raw)
	}
}

func BenchmarkDecodeLSA(b *testing.B) {
	raw := mustMarshalLSA(b, routerLSATest(b))
	b.SetBytes(int64(len(raw)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		benchLSA, benchErr = DecodeLSA(raw)
	}
}

func BenchmarkMarshalLSA(b *testing.B) {
	l := routerLSATest(b)
	b.SetBytes(int64(l.Len()))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		_, benchErr = l.Marshal()
	}
}

func BenchmarkDecodeLSUPacket(b *testing.B) {
	p := lsuPacketTest(b)
	raw := mustMarshalPacket(b, p)
	count := len(p.LSU.LSAs)
	b.SetBytes(int64(len(raw) / count))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		_, benchErr = DecodePacket(raw)
	}
}
