package rfb

import (
	"testing"
)

func zrleRect(t *testing.T, w, h uint16, tiles []byte) []byte {
	t.Helper()
	compressed := zlibCompress(t, tiles)
	r := rectHeader(0, 0, w, h, EncZRLE)
	r = appendU32(r, uint32(len(compressed)))
	return fbUpdate(append(r, compressed...))
}

func TestZRLEPaletteIndexOutOfRange(t *testing.T) {
	cfg := testConfig()
	cpp := 3
	// Palette of 2 colors, but a Packed4 run carries index 3 (2bpp MSB-first).
	var tiles []byte
	tiles = append(tiles, zrlePaletteFlag|2)
	tiles = append(tiles, pixel(0x90, 2*cpp)...)
	tiles = append(tiles, zrlePacked4)
	tiles = append(tiles, 1)          // one subrect
	tiles = append(tiles, 0b11000000) // index bits = 3, exceeds palette size 2
	tiles = append(tiles, 0x00, 0x00)

	dec, _ := NewDecoder(cfg)
	_, err := dec.Feed(zrleRect(t, 8, 8, tiles))
	assertErrIs(t, err, ErrMalformed)
}

func TestZRLEInvalidSubEncoding(t *testing.T) {
	cfg := testConfig()
	for _, sub := range []byte{3, 5, 16, 0x7F} {
		dec, _ := NewDecoder(cfg)
		_, err := dec.Feed(zrleRect(t, 8, 8, []byte{sub}))
		if err == nil {
			t.Fatalf("sub-encoding %d accepted", sub)
		}
	}
}

func TestStrictMemoryCeiling(t *testing.T) {
	cfg := testConfig()
	cfg.MaxBuffered = 256
	cfg.MaxRRESize = 256
	cfg.MaxZRLECompressed = 256
	dec, err := NewDecoder(cfg)
	if err != nil {
		t.Fatal(err)
	}

	// Feed a deliberately slow stream in tiny increments so compaction runs
	// repeatedly. The retained length and the backing array must stay bounded.
	msg := buildRawMessage()
	if len(msg) > 256 {
		msg = msg[:256] // guaranteed incomplete, but never over the cap
	}
	for i := range msg {
		if _, err := dec.Feed(msg[i : i+1]); err != nil {
			break
		}
		if dec.Buffered() > 256 {
			t.Fatalf("retained %d > cap", dec.Buffered())
		}
		if cap(dec.buf) > 256 {
			t.Fatalf("backing array %d exceeds hard cap 256", cap(dec.buf))
		}
	}
}

func TestCapturePayloads(t *testing.T) {
	cfg := testConfig()
	cfg.CapturePayloads = true
	evs, err := Parse(cfg, buildRawMessage())
	if err != nil {
		t.Fatal(err)
	}
	var found bool
	for _, ev := range evs {
		if r, ok := ev.(*RectEvent); ok && r.Raw != nil {
			if len(r.Raw.Pixels) != r.Raw.Bytes || r.Raw.Bytes == 0 {
				t.Fatalf("captured payload length mismatch")
			}
			found = true
		}
	}
	if !found {
		t.Fatal("raw rectangle event missing")
	}
}
