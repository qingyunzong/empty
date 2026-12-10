package mbus

import (
	"bytes"
	"testing"
)

func buildMixedStream(t *testing.T) []byte {
	t.Helper()
	goodLong, err := MarshalFrame(FrameLong,
		[]byte{0x53, 0x01, 0x04, 0x06, 0xAA, 0xBB, 0xCC, 0xDD})
	if err != nil {
		t.Fatal(err)
	}
	goodShort, err := MarshalFrame(FrameShort, []byte{0x5B, 0x7A})
	if err != nil {
		t.Fatal(err)
	}

	stream := []byte{0x99, 0x68, 0x03, 0x05} // garbage / partial junk
	stream = append(stream, CharSingle)
	stream = append(stream, goodLong...)
	stream = append(stream, goodShort...)
	bad := append([]byte(nil), goodLong...)
	bad[len(bad)-2] ^= 0x01 // checksum corruption
	stream = append(stream, bad...)
	stream = append(stream, CharSingle)
	return stream
}

func TestArbitraryChunkingEquivalence(t *testing.T) {
	stream := buildMixedStream(t)
	reference := feedBytes(t, stream)
	for _, chunk := range []int{1, 2, 3, 5, 7, 64, len(stream)} {
		got := feedChunks(t, stream, chunk)
		if !sameEvents(reference, got) {
			t.Fatalf("chunk size %d differs\nref=%+v\ngot=%+v", chunk, reference, got)
		}
	}
}

func FuzzDecoderStreamingEquivalence(f *testing.F) {
	long, _ := MarshalFrame(FrameLong,
		[]byte{0x53, 0x01, 0x04, 0x06, 0x01, 0x02, 0x03, 0x04, 0x0F, 0x00})
	short, _ := MarshalFrame(FrameShort, []byte{0x5B, 0x7A})
	f.Add([]byte{CharSingle})
	f.Add(short)
	f.Add(long)
	f.Add(append(append(append([]byte{0x00}, long...), short...), CharSingle))

	f.Fuzz(func(t *testing.T, data []byte) {
		reference := feedBytes(t, data)
		// Deterministic pseudo-random chunk sizes derived from the data.
		d, c := newCollectingDecoder()
		for start := 0; start < len(data); {
			n := 1 + int(data[start]%9)
			if start+n > len(data) {
				n = len(data) - start
			}
			if _, err := d.Write(data[start : start+n]); err != nil {
				t.Fatal(err)
			}
			start += n
		}
		if !sameEvents(reference, c.events) {
			t.Fatalf("streaming split not equivalent for input % x", data)
		}
	})
}

func TestEncoderDecoderRoundTrip(t *testing.T) {
	payloads := [][]byte{
		{0x53, 0x01, 0x00},
		{0x08, 0xFE, 0x04, 0x13, 0x01, 0x02, 0x03, 0x04},
	}
	var buf bytes.Buffer
	enc := NewEncoder(&buf)
	if err := enc.WriteFrame(FrameControl, nil); err != nil {
		t.Fatal(err)
	}
	if err := enc.WriteFrame(FrameShort, []byte{0x5B, 0x7A}); err != nil {
		t.Fatal(err)
	}
	for _, p := range payloads {
		if err := enc.WriteFrame(FrameLong, p); err != nil {
			t.Fatalf("encode long: %v", err)
		}
	}

	var got [][]byte
	dec := NewDecoder(WithFrameHandler(func(f *Frame) {
		got = append(got, append([]byte(nil), f.Payload()...))
	}))
	if _, err := dec.Write(buf.Bytes()); err != nil {
		t.Fatal(err)
	}
	if len(got) != 4 || len(got[0]) != 0 ||
		!bytes.Equal(got[1], []byte{0x5B, 0x7A}) {
		t.Fatalf("round trip mismatch: %+v", got)
	}
	for i, p := range payloads {
		if !bytes.Equal(got[i+2], p) {
			t.Fatalf("long payload %d mismatch", i)
		}
	}

	if _, err := MarshalFrame(FrameShort, []byte{0x01}); err == nil {
		t.Fatal("expected short frame length validation")
	}
	if _, err := MarshalFrame(FrameLong, make([]byte, 2)); err == nil {
		t.Fatal("expected long frame length validation")
	}
}
