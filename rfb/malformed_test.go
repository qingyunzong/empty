package rfb

import (
	"errors"
	"testing"
)

func assertErrIs(t *testing.T, err error, target error) {
	t.Helper()
	if err == nil {
		t.Fatalf("expected error wrapping %v, got nil", target)
	}
	if !errors.Is(err, target) {
		t.Fatalf("error %v does not wrap %v", err, target)
	}
}

func TestGeometryOverflow16Bit(t *testing.T) {
	cfg := DefaultConfig() // no viewport: 16-bit arithmetic still enforced
	dec, _ := NewDecoder(cfg)
	r := rectHeader(60000, 0, 60000, 1, EncRaw)
	_, err := dec.Feed(fbUpdate(r))
	assertErrIs(t, err, ErrGeometryOverflow)
}

func TestOutsideViewport(t *testing.T) {
	cfg := testConfig()
	dec, _ := NewDecoder(cfg)
	r := rectHeader(1900, 1070, 100, 100, EncRaw)
	_, err := dec.Feed(fbUpdate(r))
	assertErrIs(t, err, ErrOutsideViewport)
}

func TestCopyRectSourceOutsideViewport(t *testing.T) {
	cfg := testConfig()
	dec, _ := NewDecoder(cfg)
	r := rectHeader(0, 0, 16, 16, EncCopyRect)
	r = appendU16(r, 2000)
	r = appendU16(r, 2000)
	_, err := dec.Feed(fbUpdate(r))
	assertErrIs(t, err, ErrOutsideViewport)
}

func TestZeroAreaRejected(t *testing.T) {
	cfg := testConfig()
	dec, _ := NewDecoder(cfg)
	r := rectHeader(0, 0, 0, 16, EncRaw)
	_, err := dec.Feed(fbUpdate(r))
	assertErrIs(t, err, ErrMalformed)
}

func TestUnknownMessagePoison(t *testing.T) {
	cfg := testConfig()
	dec, _ := NewDecoder(cfg)
	_, err := dec.Feed([]byte{99, 0, 0, 0})
	assertErrIs(t, err, ErrUnknownMessage)
	_, err = dec.Feed([]byte{0, 0, 0, 0})
	// A poisoned decoder keeps returning the original hard error.
	assertErrIs(t, err, ErrUnknownMessage)
	dec.Reset()
	if dec.Buffered() != 0 {
		t.Fatalf("reset left buffered data")
	}
}

func TestUnsupportedEncodingPoison(t *testing.T) {
	cfg := testConfig()
	dec, _ := NewDecoder(cfg)
	r := rectHeader(0, 0, 1, 1, 777)
	_, err := dec.Feed(fbUpdate(r))
	assertErrIs(t, err, ErrUnsupportedEncoding)
}

func TestRRESubrectEscapes(t *testing.T) {
	cfg := testConfig()
	dec, _ := NewDecoder(cfg)
	bpp := 4
	r := rectHeader(0, 0, 8, 8, EncRRE)
	r = appendU32(r, 1)
	r = append(r, pixel(1, bpp)...)
	r = append(r, pixel(2, bpp)...)
	r = appendU16(r, 4)
	r = appendU16(r, 4)
	r = appendU16(r, 8) // width reaches beyond 8
	r = appendU16(r, 4)
	_, err := dec.Feed(fbUpdate(r))
	assertErrIs(t, err, ErrOutsideViewport)
}

func TestRRECarrierCap(t *testing.T) {
	cfg := testConfig()
	cfg.MaxRRESize = 16
	dec, err := NewDecoder(cfg)
	if err != nil {
		t.Fatal(err)
	}
	r := rectHeader(0, 0, 64, 64, EncRRE)
	r = appendU32(r, 10)
	r = append(r, make([]byte, 10*(cfg.BytesPerPixel+8))...)
	_, err = dec.Feed(fbUpdate(r))
	assertErrIs(t, err, ErrLimitExceeded)
}

func TestHextileReservedAndContradictoryMasks(t *testing.T) {
	cfg := testConfig()
	for _, mask := range []byte{0xE0, htMaskRaw | htMaskAnySubrects, htMaskForeground} {
		dec, _ := NewDecoder(cfg)
		r := rectHeader(0, 0, 16, 16, EncHextile)
		r = append(r, mask)
		_, err := dec.Feed(fbUpdate(r))
		assertErrIs(t, err, ErrMalformed)
	}
}

func TestHextileSubrectEscapesTile(t *testing.T) {
	cfg := testConfig()
	bpp := 4
	dec, _ := NewDecoder(cfg)
	r := rectHeader(0, 0, 16, 16, EncHextile)
	r = append(r, htMaskBackground|htMaskForeground|htMaskAnySubrects)
	r = append(r, make([]byte, 2*bpp)...)
	r = append(r, 1)
	// High nibble = size-1 (15), low nibble = origin (1): 1+16 > 16.
	r = append(r, 0xF1, 0xF1)
	_, err := dec.Feed(fbUpdate(r))
	assertErrIs(t, err, ErrOutsideViewport)
}

func TestColourMapOverflow(t *testing.T) {
	cfg := testConfig()
	dec, _ := NewDecoder(cfg)
	b := []byte{MsgSetColourMapEntries, 0}
	b = appendU16(b, 65535) // first colour in bytes 2..3
	b = appendU16(b, 2)     // count in bytes 4..5: 65535 + 2 > 65536
	b = append(b, make([]byte, 2*6)...)
	_, err := dec.Feed(b)
	assertErrIs(t, err, ErrGeometryOverflow)
}

func TestColourMapCap(t *testing.T) {
	cfg := testConfig()
	cfg.MaxColourMapEntries = 3
	dec, err := NewDecoder(cfg)
	if err != nil {
		t.Fatal(err)
	}
	b := []byte{MsgSetColourMapEntries, 0}
	b = appendU16(b, 0)
	b = appendU16(b, 4)
	_, err = dec.Feed(b)
	assertErrIs(t, err, ErrLimitExceeded)
}

func TestBufferHardCap(t *testing.T) {
	cfg := testConfig()
	cfg.MaxBuffered = 64
	cfg.MaxRRESize = 64
	cfg.MaxZRLECompressed = 64
	dec, err := NewDecoder(cfg)
	if err != nil {
		t.Fatal(err)
	}
	big := make([]byte, 128)
	big[0] = MsgFramebufferUpdate
	_, err = dec.Feed(big)
	assertErrIs(t, err, ErrBufferLimitExceeded)
	if dec.Buffered() > 64 {
		t.Fatalf("retained %d bytes beyond cap", dec.Buffered())
	}
}

func TestZRLETrailingGarbageRejected(t *testing.T) {
	cfg := testConfig()
	dec, _ := NewDecoder(cfg)
	tiles := []byte{0} // one solid tile for a 1x1 rect
	compressed := zlibCompress(t, tiles)
	compressed = append(compressed, 0xDE, 0xAD) // trailing bytes break Adler boundary
	r := rectHeader(0, 0, 1, 1, EncZRLE)
	r = appendU32(r, uint32(len(compressed)))
	r = append(r, compressed...)
	_, err := dec.Feed(fbUpdate(r))
	assertErrIs(t, err, ErrMalformed)
}

func TestZRLEDecompressCap(t *testing.T) {
	cfg := testConfig()
	cfg.MaxBuffered = 1 << 20
	cfg.MaxRRESize = 1 << 20
	cfg.MaxZRLECompressed = 64
	cfg.MaxDecompressed = 256
	dec, err := NewDecoder(cfg)
	if err != nil {
		t.Fatal(err)
	}
	tiles := make([]byte, 4096) // highly compressible zeros
	compressed := zlibCompress(t, tiles)
	r := rectHeader(0, 0, 64, 1, EncRaw) // header reused only for framing below
	_ = r
	zr := rectHeader(0, 0, 64, 64, EncZRLE)
	zr = appendU32(zr, uint32(len(compressed)))
	zr = append(zr, compressed...)
	_, err = dec.Feed(fbUpdate(zr))
	assertErrIs(t, err, ErrDecompressLimit)
}
