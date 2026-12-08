package nfs4_test

import (
	"testing"

	"prescreen.local/ps-ffec415cd7/nfs4"
)

func BenchmarkRegularCompoundRequestEncode(b *testing.B) {
	request := regularRequest()
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := request.Encode(); err != nil {
			b.Fatal(err)
		}
	}
}

func BenchmarkRegularCompoundRequestDecode(b *testing.B) {
	packet := mustEncodeRequest(b, regularRequest())
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := nfs4.DecodeCompoundRequest(packet); err != nil {
			b.Fatal(err)
		}
	}
}

func BenchmarkRegularCompoundRoundTrip(b *testing.B) {
	request := regularRequest()
	packet := mustEncodeRequest(b, request)
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		encoded, err := request.Encode()
		if err != nil {
			b.Fatal(err)
		}
		decoded, err := nfs4.DecodeCompoundRequest(encoded)
		if err != nil {
			b.Fatal(err)
		}
		if len(decoded.Ops) != 2 {
			b.Fatalf("op count = %d", len(decoded.Ops))
		}
		_ = packet
	}
}

func BenchmarkFullCompoundRequestRoundTrip(b *testing.B) {
	request := sampleRequest()
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		encoded, err := request.Encode()
		if err != nil {
			b.Fatal(err)
		}
		decoded, err := nfs4.DecodeCompoundRequest(encoded)
		if err != nil {
			b.Fatal(err)
		}
		if len(decoded.Ops) != 5 {
			b.Fatalf("op count = %d", len(decoded.Ops))
		}
	}
}

func BenchmarkRPCCompoundRoundTrip(b *testing.B) {
	request := regularRequest()
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		packet, err := nfs4.EncodeRPCCompoundRequest(request, uint32(i))
		if err != nil {
			b.Fatal(err)
		}
		decoded, err := nfs4.DecodeRPCCompoundRequest(packet)
		if err != nil {
			b.Fatal(err)
		}
		if len(decoded.Ops) != 2 {
			b.Fatalf("op count = %d", len(decoded.Ops))
		}
	}
}
