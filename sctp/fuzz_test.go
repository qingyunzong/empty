package sctp

import (
	"testing"
)

func FuzzDecodePacketNoPanic(f *testing.F) {
	seed := testSCTPPacket(&testing.T{}).Raw()
	f.Add(seed)
	f.Add(seed[:11])
	f.Add(make([]byte, 12))

	f.Fuzz(func(t *testing.T, data []byte) {
		packet, err := DecodePacketConfig(data, DecodeConfig{VerifyChecksum: false})
		if err != nil {
			if packet != nil {
				t.Fatalf("error path returned non-nil packet: %v", err)
			}
			return
		}
		reencoded, err := packet.Marshal()
		if err != nil {
			t.Fatalf("re-marshal: %v", err)
		}
		if _, err := DecodePacket(reencoded); err != nil {
			t.Fatalf("re-encoded packet rejected: %v", err)
		}
	})
}

func FuzzFrameDecoderNoPanic(f *testing.F) {
	seed := testSCTPPacket(&testing.T{}).Raw()
	encoder := NewFrameEncoder()
	frame, err := encoder.Encode(seed)
	if err != nil {
		f.Fatal(err)
	}
	f.Add(frame)
	f.Add(frame[:5])
	f.Add([]byte{0, 0, 0, 0})

	f.Fuzz(func(t *testing.T, data []byte) {
		decoder := NewFrameDecoder()
		for offset := 0; offset < len(data); {
			end := offset + 1 + (offset % 5)
			if end > len(data) {
				end = len(data)
			}
			_, _ = decoder.Write(data[offset:end])
			for {
				packet, err := decoder.Next()
				if err != nil {
					break
				}
				if len(packet) < CommonHeaderLength {
					t.Fatalf("decoded sub-header packet of %d bytes", len(packet))
				}
			}
			offset = end
		}
		_ = decoder.Close()
	})
}

func FuzzSACKNoPanic(f *testing.F) {
	f.Add(make([]byte, 12))
	f.Add([]byte{0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 0xff, 0xff})

	f.Fuzz(func(t *testing.T, data []byte) {
		chunk := Chunk{Type: ChunkSack, Value: data}
		sack, err := ParseSACK(chunk)
		if err != nil {
			return
		}
		value, err := sack.Marshal()
		if err != nil {
			t.Fatalf("marshal: %v", err)
		}
		if _, err := ParseSACK(Chunk{Type: ChunkSack, Value: value}); err != nil {
			t.Fatalf("round trip rejected: %v", err)
		}
	})
}
