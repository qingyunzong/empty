package rfb

import "testing"

func TestEncoderAllEncodingsRoundtrip(t *testing.T) {
	cfg := testConfig()
	enc, err := NewEncoder(cfg)
	if err != nil {
		t.Fatal(err)
	}

	var stream []byte

	// RRE with one subrectangle.
	rreSub := []byte{}
	rreSub = append(rreSub, pixel(0x22, 4)...)
	rreSub = appendU16(rreSub, 0)
	rreSub = appendU16(rreSub, 0)
	rreSub = appendU16(rreSub, 8)
	rreSub = appendU16(rreSub, 8)
	stream, err = enc.AppendFramebufferUpdate(stream, []RectInput{{
		X: 0, Y: 0, Width: 64, Height: 64, Encoding: EncRRE,
		RREBackground: pixel(0x11, 4),
		RRESubrects:   rreSub,
	}})
	if err != nil {
		t.Fatal(err)
	}

	// Hextile: background-only single tile.
	hex := []byte{htMaskBackground}
	hex = append(hex, pixel(0x40, 4)...)
	stream, err = enc.AppendFramebufferUpdate(stream, []RectInput{{
		X: 0, Y: 0, Width: 16, Height: 16, Encoding: EncHextile, HextileTiles: hex,
	}})
	if err != nil {
		t.Fatal(err)
	}

	// ZRLE: single solid tile.
	tileStream := []byte{0}
	stream, err = enc.AppendFramebufferUpdate(stream, []RectInput{{
		X: 0, Y: 0, Width: 8, Height: 8, Encoding: EncZRLE, ZRLETileStream: tileStream,
	}})
	if err != nil {
		t.Fatal(err)
	}

	evs, err := Parse(cfg, stream)
	if err != nil {
		t.Fatalf("Parse: %v", err)
	}

	var rects, boundaries int
	for _, ev := range evs {
		switch e := ev.(type) {
		case *RectEvent:
			rects++
			switch e.Encoding {
			case EncRRE:
				if e.RRE == nil || e.RRE.Subrects != 1 {
					t.Fatalf("bad RRE event: %#v", e.RRE)
				}
			case EncHextile:
				if e.Hextile == nil || e.Hextile.Tiles != 1 {
					t.Fatalf("bad Hextile event: %#v", e.Hextile)
				}
			case EncZRLE:
				if e.ZRLE == nil || e.ZRLE.Tiles != 1 || e.ZRLE.InflatedSize != 1 {
					t.Fatalf("bad ZRLE event: %#v", e.ZRLE)
				}
			}
		case *FramebufferUpdateEvent:
			boundaries++
		}
	}
	if rects != 3 || boundaries != 3 {
		t.Fatalf("rects=%d boundaries=%d", rects, boundaries)
	}
}

func TestEncoderRejectsBadInput(t *testing.T) {
	cfg := testConfig()
	enc, err := NewEncoder(cfg)
	if err != nil {
		t.Fatal(err)
	}

	if _, err := enc.AppendFramebufferUpdate(nil, []RectInput{{
		X: 1900, Y: 1070, Width: 100, Height: 100, Encoding: EncRaw,
		RawPixels: make([]byte, 100*100*4),
	}}); err == nil {
		t.Fatal("expected viewport rejection")
	}

	if _, err := enc.AppendFramebufferUpdate(nil, []RectInput{{
		X: 0, Y: 0, Width: 4, Height: 4, Encoding: EncRaw, RawPixels: []byte{1, 2},
	}}); err == nil {
		t.Fatal("expected raw length rejection")
	}

	badHex := []byte{0xE0} // reserved bits
	if _, err := enc.AppendFramebufferUpdate(nil, []RectInput{{
		X: 0, Y: 0, Width: 16, Height: 16, Encoding: EncHextile, HextileTiles: badHex,
	}}); err == nil {
		t.Fatal("expected hextile validation rejection")
	}

	if _, err := enc.AppendSetColourMapEntries(nil, 65535, make([]byte, 2*6)); err == nil {
		t.Fatal("expected colour map overflow rejection")
	}
}
