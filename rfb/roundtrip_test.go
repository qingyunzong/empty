package rfb

import (
	"bytes"
	"compress/zlib"
	"testing"
)

func buildRawMessage() []byte {
	r := append(rectHeader(10, 20, 4, 3, EncRaw), pixel(0xAB, 4*3*4)...)
	return fbUpdate(r)
}

func buildCopyRectMessage() []byte {
	r := rectHeader(100, 100, 16, 16, EncCopyRect)
	r = appendU16(r, 50)
	r = appendU16(r, 60)
	return fbUpdate(r)
}

func buildRREMessage() []byte {
	bpp := 4
	r := rectHeader(0, 0, 64, 64, EncRRE)
	r = appendU32(r, 2)
	r = append(r, pixel(0x11, bpp)...) // background
	// sub 1: pixel + x,y,w,h
	r = append(r, pixel(0x22, bpp)...)
	r = appendU16(r, 0)
	r = appendU16(r, 0)
	r = appendU16(r, 10)
	r = appendU16(r, 10)
	// sub 2
	r = append(r, pixel(0x33, bpp)...)
	r = appendU16(r, 20)
	r = appendU16(r, 20)
	r = appendU16(r, 5)
	r = appendU16(r, 6)
	return fbUpdate(r)
}

func buildHextileMessage() []byte {
	bpp := 4
	var r []byte
	r = append(r, rectHeader(0, 0, 16, 16, EncHextile)...)
	// Single tile: background + foreground + one non-coloured subrect.
	r = append(r, htMaskBackground)
	r = append(r, pixel(0x40, bpp)...)

	var r2 []byte
	r2 = append(r2, rectHeader(0, 0, 16, 16, EncHextile)...)
	r2 = append(r2, htMaskBackground|htMaskForeground|htMaskAnySubrects)
	r2 = append(r2, pixel(0x41, bpp)...)
	r2 = append(r2, pixel(0x42, bpp)...)
	r2 = append(r2, 1)
	r2 = append(r2, 0x00, 0x00) // pos 0,0 size 1x1

	var r3 []byte
	r3 = append(r3, rectHeader(0, 0, 16, 16, EncHextile)...)
	r3 = append(r3, htMaskRaw)
	r3 = append(r3, pixel(0x43, 16*16*bpp)...)
	return fbUpdate(r, r2, r3)
}

func zlibCompress(t *testing.T, in []byte) []byte {
	t.Helper()
	var buf bytes.Buffer
	zw := zlib.NewWriter(&buf)
	if _, err := zw.Write(in); err != nil {
		t.Fatal(err)
	}
	if err := zw.Close(); err != nil {
		t.Fatal(err)
	}
	return buf.Bytes()
}

func buildZRLEMessage(t *testing.T) []byte {
	cpp := 3
	var tiles []byte
	// Single 20x20 tile (tiles are 64x64): palette with 2 colors + packed run.
	tiles = append(tiles, zrlePaletteFlag|2)
	tiles = append(tiles, pixel(0x77, 2*cpp)...)
	tiles = append(tiles, zrlePacked2)
	tiles = append(tiles, 2)          // two subrects
	tiles = append(tiles, 0b10000000) // indices: 1, 0 (MSB-first bit stream)
	tiles = append(tiles, 0x00, 0x00) // subrect 0 at 0,0 size 1x1
	tiles = append(tiles, 0x01, 0x01) // subrect 1 at 1,1 size 2x2
	compressed := zlibCompress(t, tiles)

	r := rectHeader(0, 0, 20, 20, EncZRLE)
	r = appendU32(r, uint32(len(compressed)))
	r = append(r, compressed...)

	// Second rectangle: raw tile for stats coverage.
	var rawTile []byte
	rawTile = append(rawTile, zrleRaw)
	rawTile = append(rawTile, pixel(0x55, 20*20*cpp)...)
	compressedRaw := zlibCompress(t, rawTile)
	r2 := rectHeader(40, 40, 20, 20, EncZRLE)
	r2 = appendU32(r2, uint32(len(compressedRaw)))
	r2 = append(r2, compressedRaw...)
	return fbUpdate(r, r2)
}

func buildColourMapMessage() []byte {
	b := []byte{MsgSetColourMapEntries, 0}
	b = appendU16(b, 7) // first colour
	b = appendU16(b, 3) // count
	return append(b, pixel(0x88, 3*6)...)
}

func TestRoundtripAndSegmentation(t *testing.T) {
	cfg := testConfig()
	msgs := [][]byte{
		buildRawMessage(),
		buildCopyRectMessage(),
		buildRREMessage(),
		buildHextileMessage(),
		buildZRLEMessage(t),
		buildColourMapMessage(),
	}
	// Concatenate into one multi-message stream as well.
	var stream []byte
	for _, m := range msgs {
		stream = append(stream, m...)
	}
	msgs = append(msgs, stream)

	for idx, msg := range msgs {
		for _, chunk := range []int{1, 2, 3, 5, 7, 64, 4096, len(msg) + 1} {
			evs := feedSegmented(t, cfg, msg, chunk)
			if len(evs) == 0 {
				t.Fatalf("case %d chunk %d: no events", idx, chunk)
			}
		}
	}
}

func TestHextileMultiTileSegmentation(t *testing.T) {
	cfg := testConfig()
	bpp := 4
	// 20x20 spans four 16px tiles; every tile carries a background only.
	r := rectHeader(0, 0, 20, 20, EncHextile)
	for i := 0; i < 4; i++ {
		r = append(r, htMaskBackground)
		r = append(r, pixel(byte(0x40+i), bpp)...)
	}
	msg := fbUpdate(r)
	for _, chunk := range []int{1, 2, 3, 5, 13, 64} {
		evs := feedSegmented(t, cfg, msg, chunk)
		var rects int
		for _, ev := range evs {
			if re, ok := ev.(*RectEvent); ok {
				rects++
				if re.Hextile == nil || re.Hextile.Tiles != 4 {
					t.Fatalf("chunk %d: expected 4 tiles, got %#v", chunk, re.Hextile)
				}
			}
		}
		if rects != 1 {
			t.Fatalf("chunk %d: rect count %d", chunk, rects)
		}
	}
}

func TestEncoderRoundtrip(t *testing.T) {
	cfg := testConfig()
	enc, err := NewEncoder(cfg)
	if err != nil {
		t.Fatal(err)
	}

	var stream []byte
	stream, err = enc.AppendFramebufferUpdate(stream, []RectInput{
		{X: 10, Y: 20, Width: 4, Height: 3, Encoding: EncRaw, RawPixels: pixel(0xAB, 4*3*4)},
		{X: 100, Y: 100, Width: 16, Height: 16, Encoding: EncCopyRect, SrcX: 50, SrcY: 60},
	})
	if err != nil {
		t.Fatal(err)
	}
	stream, err = enc.AppendSetColourMapEntries(stream, 7, pixel(0x88, 3*6))
	if err != nil {
		t.Fatal(err)
	}

	evs, err := Parse(cfg, stream)
	if err != nil {
		t.Fatalf("Parse: %v", err)
	}
	if len(evs) != 4 { // 2 rects + FB boundary + colour map
		t.Fatalf("event count=%d", len(evs))
	}
}

func TestTruncationIsTransient(t *testing.T) {
	cfg := testConfig()
	msg := buildRawMessage()
	for cut := 1; cut < len(msg); cut++ {
		dec, _ := NewDecoder(cfg)
		if _, err := dec.Feed(msg[:cut]); err != nil {
			t.Fatalf("cut %d returned hard error: %v", cut, err)
		}
		if err := dec.End(); err == nil {
			t.Fatalf("cut %d: expected ErrTruncated from End", cut)
		}
		rest, err := dec.Feed(msg[cut:])
		if err != nil {
			t.Fatalf("cut %d resume failed: %v", cut, err)
		}
		if len(rest) == 0 {
			t.Fatalf("cut %d: no events after resume", cut)
		}
		if err := dec.End(); err != nil {
			t.Fatalf("cut %d End after resume: %v", cut, err)
		}
	}
}
