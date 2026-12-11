package adsb

import (
	"bytes"
	"errors"
	"testing"
)

func TestDecodeStreamReader(t *testing.T) {
	valid := append(append([]byte(nil), mustHex(t, knownKLMFrame)...), mustHex(t, cprEvenFrame)...)
	frames, err := DecodeStream(bytes.NewReader(valid))
	if err != nil || len(frames) != 2 {
		t.Fatalf("DecodeStream valid = %d frames, err=%v", len(frames), err)
	}

	stream := buildChunkEquivalenceStream(t)
	frames, err = DecodeStream(bytes.NewReader(stream))
	if !errors.Is(err, ErrCRC) {
		t.Fatalf("DecodeStream malformed error = %v, want ErrCRC", err)
	}
	if len(frames) != 8 {
		t.Fatalf("valid frames before first CRC failure = %d, want 8", len(frames))
	}
}

func TestStreamDecoderReset(t *testing.T) {
	decoder := NewStreamDecoder()
	if results := decoder.Feed([]byte{0x8D}); len(results) != 0 || decoder.Buffered() != 1 {
		t.Fatalf("pre-reset state wrong: %+v buffered=%d", results, decoder.Buffered())
	}
	decoder.Reset()
	if decoder.Buffered() != 0 || decoder.Offset() != 0 {
		t.Fatalf("reset state buffered=%d offset=%d", decoder.Buffered(), decoder.Offset())
	}

	frame := mustHex(t, knownKLMFrame)
	results := decoder.Feed(frame)
	if len(results) != 1 || results[0].Start != 0 || results[0].Err != nil {
		t.Fatalf("post-reset feed wrong: %+v", results)
	}
}
