package rfb

import (
	"errors"
	"testing"
)

func TestInvalidConfig(t *testing.T) {
	cfg := DefaultConfig()
	cfg.BytesPerPixel = 8
	if _, err := NewDecoder(cfg); !errors.Is(err, ErrInvalidConfig) {
		t.Fatalf("bpp: %v", err)
	}

	cfg = DefaultConfig()
	cfg.MaxRRESize = cfg.MaxBuffered + 1
	if _, err := NewEncoder(cfg); !errors.Is(err, ErrInvalidConfig) {
		t.Fatalf("rre cap: %v", err)
	}

	cfg = DefaultConfig()
	cfg.MaxDecompressed = cfg.MaxZRLECompressed - 1
	if _, err := NewDecoder(cfg); !errors.Is(err, ErrInvalidConfig) {
		t.Fatalf("decompress cap: %v", err)
	}
}

func TestDefaultsFillZeroLimits(t *testing.T) {
	dec, err := NewDecoder(Config{BytesPerPixel: 2})
	if err != nil {
		t.Fatal(err)
	}
	if dec.cfg.MaxBuffered == 0 || dec.cfg.MaxSubrects == 0 || dec.cfg.MaxDecompressed == 0 {
		t.Fatal("zero limits were not defaulted")
	}
}

func TestSmallBytesPerPixelRawAndZRLE(t *testing.T) {
	cfg := DefaultConfig()
	cfg.BytesPerPixel = 1

	// Raw rectangle with 1bpp.
	r := append(rectHeader(0, 0, 3, 2, EncRaw), pixel(0x01, 6)...)
	if _, err := Parse(cfg, fbUpdate(r)); err != nil {
		t.Fatalf("raw 1bpp: %v", err)
	}

	// ZRLE solid tile uses cpp=1 when bpp<3.
	msg := zrleRect(t, 4, 4, []byte{0})
	evs, err := Parse(cfg, msg)
	if err != nil {
		t.Fatalf("zrle 1bpp: %v", err)
	}
	for _, ev := range evs {
		if re, ok := ev.(*RectEvent); ok && re.ZRLE != nil && re.ZRLE.Tiles != 1 {
			t.Fatalf("zrle tile count=%d", re.ZRLE.Tiles)
		}
	}
}

func TestFramebufferUpdateCountCap(t *testing.T) {
	c := DefaultConfig()
	c.MaxRectangles = 1
	dec, _ := NewDecoder(c)
	b := []byte{MsgFramebufferUpdate, 0}
	b = appendU16(b, 2)
	_, err := dec.Feed(b)
	if !errors.Is(err, ErrLimitExceeded) {
		t.Fatalf("got %v", err)
	}
}

func TestColourMapBadPayload(t *testing.T) {
	cfg := DefaultConfig()
	enc, _ := NewEncoder(cfg)
	if _, err := enc.AppendSetColourMapEntries(nil, 0, []byte{1, 2, 3}); err == nil {
		t.Fatal("expected non-multiple payload rejection")
	}
	if _, err := enc.AppendSetColourMapEntries(nil, 0, nil); err == nil {
		t.Fatal("expected empty payload rejection")
	}
}

func TestMultiMessageStreamAndPadding(t *testing.T) {
	cfg := testConfig()
	dec, _ := NewDecoder(cfg)

	// Non-zero padding byte is tolerated but flagged.
	r := append(rectHeader(0, 0, 1, 1, EncCopyRect), 0, 0, 0, 0)
	msg := fbUpdate(r)
	msg[1] = 0x7F
	evs, err := dec.Feed(msg)
	if err != nil {
		t.Fatal(err)
	}
	var sawPadding bool
	for _, ev := range evs {
		if fb, ok := ev.(*FramebufferUpdateEvent); ok {
			sawPadding = fb.HasPadding
		}
	}
	if !sawPadding {
		t.Fatal("padding flag not propagated")
	}

	cm := buildColourMapMessage()
	if _, err := dec.Feed(cm); err != nil {
		t.Fatalf("second message after clean boundary: %v", err)
	}
	if err := dec.End(); err != nil {
		t.Fatalf("End: %v", err)
	}
}
