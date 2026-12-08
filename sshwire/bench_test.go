package sshwire

import (
	"testing"
)

func makePacketStream(n int, payloadSize int) []byte {
	payload := make([]byte, payloadSize)
	payload[0] = MsgIgnore
	frame := buildFrame(payload, 8)
	stream := make([]byte, n*len(frame))
	for i := 0; i < n; i++ {
		copy(stream[i*len(frame):], frame)
	}
	return stream
}

// BenchmarkStreamLargeWrites measures single-core streaming throughput when
// bytes arrive in large fragments (the common tap/reassembly case).
func BenchmarkStreamLargeWrites(b *testing.B) {
	stream := makePacketStream(256, 32*1024)
	r, _ := NewReader(WithBinaryOnly(), WithBlockSize(8), WithBufferSize(len(stream)+64))
	b.SetBytes(int64(len(stream)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		r.Reset()
		if _, err := r.Write(stream); err != nil {
			b.Fatal(err)
		}
		var pk Packet
		for r.Poll(&pk) == StatusOK {
			if pk.Type != MsgIgnore {
				b.Fatal("bad packet")
			}
		}
	}
}

// BenchmarkStreamSmallWrites measures the adversarial byte-fragmented path
// (128-byte writes) which still must stay allocation-free after warm-up.
func BenchmarkStreamSmallWrites(b *testing.B) {
	stream := makePacketStream(64, 4096)
	const chunk = 128
	// Pre-size so the whole fragmented stream fits; the measured loop then
	// exercises pure buffer reuse (the steady-state middlebox condition).
	r, _ := NewReader(WithBinaryOnly(), WithBlockSize(8), WithBufferSize(len(stream)+chunk))
	b.SetBytes(int64(len(stream)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		r.Reset()
		for pos := 0; pos < len(stream); pos += chunk {
			end := pos + chunk
			if end > len(stream) {
				end = len(stream)
			}
			if _, err := r.Write(stream[pos:end]); err != nil {
				b.Fatal(err)
			}
			var pk Packet
			for r.Poll(&pk) == StatusOK {
			}
		}
	}
}

// BenchmarkSplitPackets measures the one-shot helper on a contiguous buffer.
func BenchmarkSplitPackets(b *testing.B) {
	stream := makePacketStream(128, 16*1024)
	b.SetBytes(int64(len(stream)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		pkts, rem, err := SplitPackets(stream, WithBlockSize(8))
		if err != nil || len(rem) != 0 || len(pkts) != 128 {
			b.Fatalf("pkts=%d rem=%d err=%v", len(pkts), len(rem), err)
		}
	}
}

// BenchmarkKEXInit measures typed frame parsing.
func BenchmarkKEXInit(b *testing.B) {
	cookie := make([]byte, 16)
	payload := kexPayload(cookie, false)
	b.ReportAllocs()
	b.SetBytes(int64(len(payload)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		k, err := ParseKEXInit(payload)
		if err != nil || len(k.KEXAlgorithms) != 2 {
			b.Fatal(err)
		}
	}
}

func BenchmarkEncoder(b *testing.B) {
	enc, _ := NewEncoder(8, zeroReader{})
	payload := make([]byte, 32*1024)
	b.ReportAllocs()
	b.SetBytes(int64(len(payload)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := enc.Packet(payload); err != nil {
			b.Fatal(err)
		}
	}
}
