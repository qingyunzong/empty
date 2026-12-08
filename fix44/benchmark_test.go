package fix44_test

import (
	"testing"

	"prescreen.local/ps-e60d364dfe/fix44"
)

var benchmarkFrame = func() []byte {
	frame, err := fix44.Encode(sampleMessage(42))
	if err != nil {
		panic(err)
	}
	return frame
}()

func BenchmarkDecodeFIX44(b *testing.B) {
	b.ReportAllocs()
	b.SetBytes(int64(len(benchmarkFrame)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := fix44.Decode(benchmarkFrame); err != nil {
			b.Fatal(err)
		}
	}
}

func BenchmarkEncodeFIX44(b *testing.B) {
	message := sampleMessage(42)
	var sink []byte
	b.ReportAllocs()
	b.SetBytes(int64(len(benchmarkFrame)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		frame, err := fix44.Encode(message)
		if err != nil {
			b.Fatal(err)
		}
		sink = frame
	}
	_ = sink
}

func BenchmarkStreamFeedAndNext(b *testing.B) {
	decoder := fix44.NewStreamDecoder()
	b.ReportAllocs()
	b.SetBytes(int64(len(benchmarkFrame)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if err := decoder.Feed(benchmarkFrame); err != nil {
			b.Fatal(err)
		}
		message, err := decoder.Next()
		if err != nil {
			b.Fatal(err)
		}
		if message == nil {
			b.Fatal("nil message")
		}
	}
}

func BenchmarkStreamBatchDrain(b *testing.B) {
	const batchSize = 1024
	batch := make([]byte, 0, len(benchmarkFrame)*batchSize)
	for i := 0; i < batchSize; i++ {
		batch = append(batch, benchmarkFrame...)
	}

	b.ReportAllocs()
	b.SetBytes(int64(len(batch)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		decoder := fix44.NewStreamDecoder()
		if err := decoder.Feed(batch); err != nil {
			b.Fatal(err)
		}
		if err := decoder.Close(); err != nil {
			b.Fatal(err)
		}
		for j := 0; j < batchSize; j++ {
			message, err := decoder.Next()
			if err != nil {
				b.Fatal(err)
			}
			if message == nil {
				b.Fatal("nil message")
			}
		}
	}
}
