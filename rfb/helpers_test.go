package rfb

import (
	"bytes"
	"testing"
)

func testConfig() Config {
	c := DefaultConfig()
	c.ViewportW = 1920
	c.ViewportH = 1080
	return c
}

// feedSegmented feeds data in chunks of the given size and asserts the event
// stream matches whole-buffer parsing exactly.
func feedSegmented(t *testing.T, cfg Config, data []byte, chunk int) []Event {
	t.Helper()
	whole, err := Parse(cfg, data)
	if err != nil {
		t.Fatalf("whole-feed parse failed: %v", err)
	}

	dec, err := NewDecoder(cfg)
	if err != nil {
		t.Fatalf("NewDecoder: %v", err)
	}
	var got []Event
	for off := 0; off < len(data); off += chunk {
		end := off + chunk
		if end > len(data) {
			end = len(data)
		}
		ev, ferr := dec.Feed(data[off:end])
		if ferr != nil {
			t.Fatalf("segmented feed at %d: %v", off, ferr)
		}
		got = append(got, ev...)
	}
	if err := dec.End(); err != nil {
		t.Fatalf("End: %v", err)
	}
	if len(got) != len(whole) {
		t.Fatalf("event count mismatch: segmented=%d whole=%d", len(got), len(whole))
	}
	for i := range got {
		if eventKey(got[i]) != eventKey(whole[i]) {
			t.Fatalf("event %d mismatch:\n segmented=%#v\n whole=%#v", i, got[i], whole[i])
		}
	}
	return got
}

func eventKey(ev Event) string {
	switch e := ev.(type) {
	case *FramebufferUpdateEvent:
		return "FB:" + itoa(int(e.UpdateID)) + ":" + itoa(e.Count)
	case *RectEvent:
		return "R:" + itoa(int(e.Encoding)) + ":" + itoa(int(e.X)) + "," + itoa(int(e.Y)) +
			":" + itoa(int(e.Width)) + "x" + itoa(int(e.Height)) +
			":" + rectDetailKey(e)
	case *ColourMapEvent:
		return "CM:" + itoa(int(e.FirstColour)) + ":" + itoa(e.Count)
	default:
		return "?"
	}
}

func rectDetailKey(e *RectEvent) string {
	switch {
	case e.CopyRect != nil:
		return "copy:" + itoa(int(e.CopyRect.SrcX)) + "," + itoa(int(e.CopyRect.SrcY))
	case e.RRE != nil:
		return "rre:" + itoa(e.RRE.Subrects)
	case e.Hextile != nil:
		return "hex:" + itoa(e.Hextile.Tiles) + ":" + itoa(e.Hextile.Subrects) + ":" + itoa(e.Hextile.RawTiles)
	case e.ZRLE != nil:
		return "zrle:" + itoa(e.ZRLE.Tiles) + ":" + itoa(e.ZRLE.Subrects) + ":" + itoa(e.ZRLE.RawTiles)
	case e.Raw != nil:
		return "raw:" + itoa(e.Raw.Bytes)
	default:
		return "-"
	}
}

func itoa(n int) string {
	if n == 0 {
		return "0"
	}
	var b [24]byte
	i := len(b)
	neg := n < 0
	if neg {
		n = -n
	}
	for n > 0 {
		i--
		b[i] = byte('0' + n%10)
		n /= 10
	}
	if neg {
		i--
		b[i] = '-'
	}
	return string(b[i:])
}

func appendU16(b []byte, v uint16) []byte {
	return append(b, byte(v>>8), byte(v))
}

func appendU32(b []byte, v uint32) []byte {
	return append(b, byte(v>>24), byte(v>>16), byte(v>>8), byte(v))
}

func appendI32(b []byte, v int32) []byte { return appendU32(b, uint32(v)) }

func rectHeader(x, y, w, h uint16, enc int32) []byte {
	b := appendU16(nil, x)
	b = appendU16(b, y)
	b = appendU16(b, w)
	b = appendU16(b, h)
	b = appendI32(b, enc)
	return b
}

func fbUpdate(rects ...[]byte) []byte {
	b := []byte{MsgFramebufferUpdate, 0}
	b = appendU16(b, uint16(len(rects)))
	for _, r := range rects {
		b = append(b, r...)
	}
	return b
}

func pixel(v byte, n int) []byte { return bytes.Repeat([]byte{v}, n) }
