package sctp

import (
	"testing"
)

func benchmarkPacket(b *testing.B) []byte {
	b.Helper()
	sack := SACK{
		CumulativeTSNAck: 41,
		AdvertisedRwnd:   128000,
		GapAckBlocks:     []GapAckBlock{{Start: 2, End: 3}, {Start: 5, End: 9}},
		DuplicateTSNs:    []uint32{44, 47},
	}
	sackChunk, err := sack.Chunk(0)
	if err != nil {
		b.Fatal(err)
	}
	data := DATA{
		TSN:              7,
		StreamIdentifier: 1,
		StreamSequence:   3,
		UserData:         []byte("hello-sctp"),
	}
	raw, err := MarshalPacket(
		Header{SourcePort: 5000, DestinationPort: 6000, VerificationTag: 1},
		[]Chunk{data.Chunk(3), sackChunk},
	)
	if err != nil {
		b.Fatal(err)
	}
	return raw
}

func BenchmarkDecodePacket(b *testing.B) {
	raw := benchmarkPacket(b)
	b.ReportAllocs()
	b.SetBytes(int64(len(raw)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := DecodePacket(raw); err != nil {
			b.Fatal(err)
		}
	}
}

func BenchmarkWalkPacket(b *testing.B) {
	raw := benchmarkPacket(b)
	b.ReportAllocs()
	b.SetBytes(int64(len(raw)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		_, err := WalkPacket(raw, true, func(index int, chunk Chunk) error {
			if chunk.Type == ChunkSack {
				if _, err := ParseSACK(chunk); err != nil {
					return err
				}
			}
			return nil
		})
		if err != nil {
			b.Fatal(err)
		}
	}
}

func BenchmarkMarshalPacket(b *testing.B) {
	raw := benchmarkPacket(b)
	packet, err := DecodePacket(raw)
	if err != nil {
		b.Fatal(err)
	}
	b.ReportAllocs()
	b.SetBytes(int64(len(raw)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := packet.Marshal(); err != nil {
			b.Fatal(err)
		}
	}
}

func BenchmarkFrameDecode(b *testing.B) {
	raw := benchmarkPacket(b)
	frame, err := NewFrameEncoder().Encode(raw)
	if err != nil {
		b.Fatal(err)
	}
	decoder := NewFrameDecoder()
	b.ReportAllocs()
	b.SetBytes(int64(len(frame)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := decoder.Write(frame); err != nil {
			b.Fatal(err)
		}
		if _, err := decoder.Next(); err != nil {
			b.Fatal(err)
		}
	}
}

func BenchmarkCRC32C(b *testing.B) {
	raw := benchmarkPacket(b)
	b.ReportAllocs()
	b.SetBytes(int64(len(raw)))
	b.ResetTimer()
	var sink uint32
	for i := 0; i < b.N; i++ {
		sink = recomputeChecksum(raw)
	}
	_ = sink
}
