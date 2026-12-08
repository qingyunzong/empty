package pgwire

import (
	"errors"
	"testing"
)

// FuzzDecoder feeds arbitrary byte streams through both phases with random
// chunking. Invariant: no panic, and after Reset well-formed frames decode
// exactly as they do on a fresh decoder (zero state pollution).
func FuzzDecoder(f *testing.F) {
	f.Add([]byte{0, 0, 0, 8, 4, 0xd2, 0x16, 0x2f}, byte(1), byte(1))
	f.Add([]byte{'Q', 0, 0, 0, 5, 0, 'S', 0, 0, 0, 4}, byte(2), byte(3))
	f.Add([]byte{0, 0, 0, 3}, byte(1), byte(2))
	f.Add([]byte{'B', 0xff, 0xff, 0xff, 0xff}, byte(2), byte(1))

	f.Fuzz(func(t *testing.T, stream []byte, phaseByte byte, chunkByte byte) {
		phase := PhaseStartup
		if phaseByte%2 == 0 {
			phase = PhaseNormal
		}
		maxChunk := int(chunkByte%32) + 1

		d := &Decoder{Phase: phase, MaxFrameSize: 256, TrackCopy: true}
		pos := 0
		for pos < len(stream) {
			end := pos + maxChunk
			if end > len(stream) {
				end = len(stream)
			}
			_ = d.Write(stream[pos:end])
			pos = end

			// Drain everything available, including recoverable errors.
			for {
				fr, err := d.Next()
				if errors.Is(err, ErrNeedMoreData) {
					break
				}
				if err != nil {
					if !errors.Is(err, ErrFrameTooLarge) &&
						!errors.Is(err, ErrBadLength) &&
						!errors.Is(err, ErrHardError) {
						t.Fatalf("unexpected error class: %v", err)
					}
					break
				}
				if fr.Kind != KindLabeled && fr.Kind != KindStartup && fr.Kind != KindNegotiation {
					t.Fatalf("unknown frame kind %d", fr.Kind)
				}
				// Payload must stay inside declared bounds.
				if fr.Kind == KindNegotiation && len(fr.Payload) != 1 {
					t.Fatal("negotiation frame must hold one byte")
				}
			}
		}
		_ = d.InputEOF()

		// After Reset, a known-good stream must decode identically to a
		// fresh decoder (proves no state pollution survives Reset).
		good := makeGoodStream(phase)
		d.Reset()
		fresh := &Decoder{Phase: phase, MaxFrameSize: 256, TrackCopy: true}
		if err := d.Write(good); err != nil {
			t.Fatalf("reset decoder rejected good stream: %v", err)
		}
		if err := fresh.Write(good); err != nil {
			t.Fatal(err)
		}
		assertDecodersEqual(t, d, fresh)
	})
}

func makeGoodStream(phase Phase) []byte {
	if phase == PhaseStartup {
		return startupFrame([]byte{0, 3, 0, 0, 'u', 0, 0})
	}
	return labeledFrame(nil, TagSync, nil)
}

// FuzzStream exercises the zero-allocation cursor parser with arbitrary
// streams and random chunking, asserting no panic and clean post-Reset
// behavior identical to a fresh parser.
func FuzzStream(f *testing.F) {
	f.Add([]byte{0, 0, 0, 8, 4, 0xd2, 0x16, 0x2f}, byte(1), byte(1))
	f.Add([]byte{'Q', 0, 0, 0, 5, 0, 'S', 0, 0, 0, 4}, byte(2), byte(3))
	f.Fuzz(func(t *testing.T, stream []byte, phaseByte byte, chunkByte byte) {
		phase := PhaseStartup
		if phaseByte%2 == 0 {
			phase = PhaseNormal
		}
		maxChunk := int(chunkByte%32) + 1

		var s Stream
		s.Phase = phase
		s.MaxFrameSize = 256
		s.TrackCopy = true

		pos := 0
		for pos < len(stream) {
			end := pos + maxChunk
			if end > len(stream) {
				end = len(stream)
			}
			if err := s.Write(stream[pos:end]); err != nil {
				if !errors.Is(err, ErrBadLength) && !errors.Is(err, ErrHardError) {
					t.Fatalf("unexpected write error: %v", err)
				}
				break
			}
			for s.Scan() {
				if err := s.Err(); err != nil {
					if !errors.Is(err, ErrFrameTooLarge) &&
						!errors.Is(err, ErrBadLength) &&
						!errors.Is(err, ErrHardError) {
						t.Fatalf("unexpected scan error: %v", err)
					}
					continue
				}
				fr := s.Frame()
				if fr.Kind != KindLabeled && fr.Kind != KindStartup && fr.Kind != KindNegotiation {
					t.Fatalf("unknown kind %d", fr.Kind)
				}
				if fr.Kind == KindNegotiation && len(fr.Payload) != 1 {
					t.Fatal("negotiation payload must be one byte")
				}
			}
			pos = end
		}
		_ = s.InputEOF()

		good := makeGoodStream(phase)
		s.Reset()
		var fresh Stream
		fresh.Phase = phase
		fresh.MaxFrameSize = 256
		fresh.TrackCopy = true
		if err := s.Write(good); err != nil {
			t.Fatalf("reset parser rejected good stream: %v", err)
		}
		if err := fresh.Write(good); err != nil {
			t.Fatal(err)
		}
		assertStreamsEqual(t, &s, &fresh)
	})
}

func assertStreamsEqual(t *testing.T, a, b *Stream) {
	t.Helper()
	for {
		na, nb := a.Scan(), b.Scan()
		if na != nb {
			t.Fatalf("scan availability mismatch: %v vs %v", na, nb)
		}
		if !na {
			if !errors.Is(a.Err(), b.Err()) && !(a.Err() == nil && b.Err() == nil) {
				t.Fatalf("post-reset error mismatch: %v vs %v", a.Err(), b.Err())
			}
			return
		}
		fa, fb := a.Frame(), b.Frame()
		if fa.Tag != fb.Tag || fa.Kind != fb.Kind || string(fa.Payload) != string(fb.Payload) {
			t.Fatalf("post-reset frame mismatch: %+v vs %+v", fa, fb)
		}
	}
}

func assertDecodersEqual(t *testing.T, a, b *Decoder) {
	t.Helper()
	for {
		fa, ea := a.Next()
		fb, eb := b.Next()
		if !errors.Is(ea, eb) && !(ea == nil && eb == nil) {
			t.Fatalf("post-reset error mismatch: %v vs %v", ea, eb)
		}
		if errors.Is(ea, ErrNeedMoreData) {
			return
		}
		if ea != nil {
			continue
		}
		if fa.Tag != fb.Tag || fa.Kind != fb.Kind ||
			string(fa.Payload) != string(fb.Payload) {
			t.Fatalf("post-reset frame mismatch: %+v vs %+v", fa, fb)
		}
	}
}

// FuzzBindParser guarantees the typed Bind parser never panics and only
// returns documented error classes on arbitrary payloads.
func FuzzBindParser(f *testing.F) {
	f.Add([]byte{0, 0, 0, 0, 0, 0})
	f.Fuzz(func(t *testing.T, payload []byte) {
		msg, err := ParseBind(payload)
		if err == nil {
			if msg == nil {
				t.Fatal("nil message with nil error")
			}
			switch {
			case errors.Is(err, ErrCountMismatch),
				errors.Is(err, ErrOutOfBounds),
				errors.Is(err, ErrUnterminatedString),
				errors.Is(err, ErrTrailingBytes):
				t.Fatalf("error returned but not detected: %v", err)
			}
		}

		// The Reader cursor must stay panic-free too.
		r := NewReader(payload)
		for r.Len() > 0 {
			switch r.Pos() % 4 {
			case 0:
				_ = r.Byte()
			case 1:
				_ = r.Uint16()
			case 2:
				_ = r.Uint32()
			default:
				_ = r.CString()
			}
			if r.Err() != nil {
				break
			}
		}
	})
}

// FuzzEncoderRoundTrip encodes Bind specs generated from fuzz bytes and
// ensures every accepted frame decodes back to equivalent fields.
func FuzzEncoderRoundTrip(f *testing.F) {
	f.Add(uint16(2), byte(0), byte(0))
	f.Fuzz(func(t *testing.T, count uint16, mode byte, fill byte) {
		n := int(count % 64)
		spec := BindSpec{
			Portal:    "portal",
			Statement: "stmt",
			Params:    make([][]byte, n),
		}
		switch mode % 3 {
		case 0: // all text, no format codes
		case 1: // one shared binary code
			spec.ParamFormats = []uint16{1}
		default: // per-parameter codes
			spec.ParamFormats = make([]uint16, n)
			for i := range spec.ParamFormats {
				spec.ParamFormats[i] = uint16(i % 2)
			}
		}
		for i := 0; i < n; i++ {
			if fill%2 == 0 {
				spec.Params[i] = nil // NULL
			} else {
				v := make([]byte, int(fill%16))
				for j := range v {
					v[j] = byte(i + j)
				}
				spec.Params[i] = v
			}
		}
		e := &Encoder{MaxFrameSize: 4096}
		raw, err := e.EncodeBind(spec)
		if err != nil {
			if !errors.Is(err, ErrFrameTooLarge) && !errors.Is(err, ErrCountMismatch) {
				t.Fatalf("unexpected encode error: %v", err)
			}
			return
		}
		back, err := ParseBind(raw[5:])
		if err != nil {
			t.Fatalf("round trip parse: %v", err)
		}
		if len(back.Params) != n || back.Portal != spec.Portal || back.Statement != spec.Statement {
			t.Fatalf("round trip mismatch: %+v", back)
		}
		for i := 0; i < n; i++ {
			if (spec.Params[i] == nil) != (back.Params[i].Value == nil) {
				t.Fatalf("param %d nullity mismatch", i)
			}
			if spec.Params[i] != nil && string(spec.Params[i]) != string(back.Params[i].Value) {
				t.Fatalf("param %d value mismatch", i)
			}
		}
	})
}
