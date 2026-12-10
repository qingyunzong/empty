package sbe_test

import (
	"testing"

	"prescreen.local/ps-877bc5ccb7/sbe"
)

func benchmarkMarketFrame() []byte {
	frame, err := sbe.AppendMarket(nil, sampleMarketSnapshot())
	if err != nil {
		panic(err)
	}
	return frame
}

func BenchmarkDecodeMarket(b *testing.B) {
	frame := benchmarkMarketFrame()
	var snapshot sbe.MarketSnapshot
	b.SetBytes(int64(len(frame)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if err := sbe.DecodeMarketInto(frame, &snapshot); err != nil {
			b.Fatal(err)
		}
	}
}

func BenchmarkVerifyMarketSchema(b *testing.B) {
	frame := benchmarkMarketFrame()
	b.SetBytes(int64(len(frame)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := sbe.VerifyFrame(frame, sbe.MarketSchema); err != nil {
			b.Fatal(err)
		}
	}
}

func BenchmarkEncodeMarket(b *testing.B) {
	snapshot := sampleMarketSnapshot()
	frame := mustEncodeMarket(b, snapshot)
	dst := make([]byte, len(frame))
	b.SetBytes(int64(len(frame)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if err := sbe.EncodeMarket(dst, snapshot); err != nil {
			b.Fatal(err)
		}
	}
}

func BenchmarkStreamVerifyMarket(b *testing.B) {
	frame := benchmarkMarketFrame()
	reader := &chunkReader{data: frame, size: 4096}
	decoder := sbe.NewStreamDecoder(reader, sbe.MarketSchema)
	b.SetBytes(int64(len(frame)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		reader.pos = 0
		_, err := decoder.VerifyNext()
		if err != nil {
			b.Fatal(err)
		}
	}
}
