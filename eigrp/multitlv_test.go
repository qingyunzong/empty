package eigrp

import (
	"bytes"
	"io"
	"math/rand"
	"testing"
)

// buildMultiTLVFrame assembles a single frame carrying several TLVs.
func buildMultiTLVFrame(seq uint32) []byte {
	frame := rawHeader(2, OpcodeHello, FlagInit, seq, 3, 65099)
	// Reuse TLV bodies from existing valid builders.
	frame = append(frame, validParametersFrame(seq)[HeaderLen:]...)
	frame = append(frame, validSoftwareFrame(seq)[HeaderLen:]...)
	frame = append(frame, rawTLV(0x6666, []byte{1, 2, 3, 4})...)
	return withChecksum(frame)
}

func TestMultiTLVFrameRoundTripAndStream(t *testing.T) {
	frame := buildMultiTLVFrame(1)

	pkt, err := Unmarshal(frame)
	if err != nil {
		t.Fatalf("one-shot decode: %v", err)
	}
	if len(pkt.TLV) != 3 {
		t.Fatalf("want 3 TLVs, got %d", len(pkt.TLV))
	}
	out, err := pkt.Marshal()
	if err != nil || !bytes.Equal(out, frame) {
		t.Fatalf("multi-tlv round trip failed: %v", err)
	}

	// Whole, random and byte-wise feeds must all yield one frame holding
	// all three TLVs, followed by clean EOF.
	stream := bytes.Repeat(frame, 3)
	feeders := fragmentedFeeders(rand.New(rand.NewSource(99)), stream)
	for i, feeder := range feeders {
		d := NewDecoder()
		for _, chunk := range feeder {
			if _, err := d.Write(chunk); err != nil {
				t.Fatalf("feeder %d: %v", i, err)
			}
		}
		if err := d.Close(); err != nil {
			t.Fatal(err)
		}
		frames := 0
		for {
			p, err := d.Next()
			if err == io.EOF {
				break
			}
			if err != nil {
				t.Fatalf("feeder %d: %v", i, err)
			}
			if len(p.TLV) != 3 {
				t.Fatalf("feeder %d: want 3 TLVs, got %d", i, len(p.TLV))
			}
			frames++
		}
		if frames != 3 {
			t.Fatalf("feeder %d: want 3 frames, got %d", i, frames)
		}
	}
}
