package bgp

import (
	"testing"
	"time"
)

var benchmarkSink *Message

func typicalUpdateWire() []byte {
	update := &UpdateMessage{
		HasOrigin: true,
		Origin:    0,
		ASPath: &ASPath{Width: 2, Segments: []ASPathSegment{
			{Type: 2, ASNs: []uint32{65001}},
		}},
		NextHop:      []byte{192, 168, 1, 1},
		HasLocalPref: true,
		LocalPref:    100,
		NLRI: []Prefix{
			{AFI: AFIIPv4, Bits: 24, Bytes: []byte{10, 0, 0}},
		},
	}
	return mustEncode(&Message{Type: TypeUpdate, Update: update})
}

func BenchmarkDecodeTypicalUpdate(b *testing.B) {
	wire := typicalUpdateWire()
	b.ReportAllocs()
	start := time.Now()
	var message *Message
	for i := 0; i < b.N; i++ {
		decoded, err := DecodeMessage(wire)
		if err != nil {
			b.Fatalf("decode: %v", err)
		}
		message = decoded
	}
	elapsed := time.Since(start)
	benchmarkSink = message
	b.ReportMetric(float64(b.N)/elapsed.Seconds(), "messages/s")
}

func BenchmarkStreamDecoderTypicalPooled(b *testing.B) {
	wire := typicalUpdateWire()
	pool := NewBufferPool()
	decoder := NewStreamDecoder(&repeatReader{data: wire}, WithStreamBufferPool(pool))
	b.ReportAllocs()
	start := time.Now()
	for i := 0; i < b.N; i++ {
		message, err := decoder.Next()
		if err != nil {
			b.Fatalf("stream decode: %v", err)
		}
		if len(message.Update.NLRI) != 1 {
			b.Fatalf("unexpected NLRI count %d", len(message.Update.NLRI))
		}
		message.Release()
	}
	elapsed := time.Since(start)
	benchmarkSink = nil
	b.ReportMetric(float64(b.N)/elapsed.Seconds(), "messages/s")
}

func BenchmarkDecodeUpdate(b *testing.B) {
	wire := testUpdateWire()
	b.ReportAllocs()
	start := time.Now()
	var message *Message
	for i := 0; i < b.N; i++ {
		decoded, err := DecodeMessage(wire)
		if err != nil {
			b.Fatalf("decode: %v", err)
		}
		message = decoded
	}
	elapsed := time.Since(start)
	benchmarkSink = message
	b.ReportMetric(float64(b.N)/elapsed.Seconds(), "messages/s")
}

func BenchmarkDecodeMPReachIPv6(b *testing.B) {
	wire := testMPReachWire()
	b.ReportAllocs()
	start := time.Now()
	var message *Message
	for i := 0; i < b.N; i++ {
		decoded, err := DecodeMessage(wire)
		if err != nil {
			b.Fatalf("decode MP: %v", err)
		}
		message = decoded
	}
	elapsed := time.Since(start)
	benchmarkSink = message
	b.ReportMetric(float64(b.N)/elapsed.Seconds(), "messages/s")
}

func BenchmarkStreamDecoderPooled(b *testing.B) {
	wire := testUpdateWire()
	pool := NewBufferPool()
	decoder := NewStreamDecoder(&repeatReader{data: wire}, WithStreamBufferPool(pool))
	b.ReportAllocs()
	start := time.Now()
	for i := 0; i < b.N; i++ {
		message, err := decoder.Next()
		if err != nil {
			b.Fatalf("stream decode: %v", err)
		}
		if len(message.Update.NLRI) != 2 {
			b.Fatalf("unexpected NLRI count %d", len(message.Update.NLRI))
		}
		message.Release()
	}
	elapsed := time.Since(start)
	benchmarkSink = nil
	b.ReportMetric(float64(b.N)/elapsed.Seconds(), "messages/s")
}
