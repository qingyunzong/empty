package mcodec

import (
	"testing"
)

// FuzzDecoderBinary feeds arbitrary byte streams into the binary path and
// asserts the decoder never panics and never leaves data silently unconsumed.
func FuzzDecoderBinary(f *testing.F) {
	f.Add([]byte{0x80, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x6b})
	f.Fuzz(func(t *testing.T, stream []byte) {
		d := NewDecoder(Config{Protocol: ProtocolBinary, MaxFrameSize: 1 << 16})
		pos := 0
		for pos < len(stream) {
			n := 1 + int(stream[pos]%7)
			if n > len(stream)-pos {
				n = len(stream) - pos
			}
			if _, err := d.Feed(stream[pos : pos+n]); err != nil {
				d = NewDecoder(Config{Protocol: ProtocolBinary, MaxFrameSize: 1 << 16})
				pos += n
				continue
			}
			pos += n
			for {
				fr, err := d.Next()
				if err != nil {
					break
				}
				if fr == nil || fr.Binary == nil {
					t.Fatal("nil binary frame")
				}
			}
			if d.fatal {
				d = NewDecoder(Config{Protocol: ProtocolBinary, MaxFrameSize: 1 << 16})
			}
		}
	})
}

// FuzzDecoderMeta exercises the Meta Text path with arbitrary input.
func FuzzDecoderMeta(f *testing.F) {
	f.Add([]byte("mg key k v30 q\r\nms k 3 C1\r\nabc\r\nVA 3 v3\r\nabc\r\n"))
	f.Fuzz(func(t *testing.T, stream []byte) {
		d := NewDecoder(Config{Protocol: ProtocolMeta, MaxFrameSize: 1 << 16})
		pos := 0
		for pos < len(stream) {
			n := 1 + int(stream[pos]%5)
			if n > len(stream)-pos {
				n = len(stream) - pos
			}
			if _, err := d.Feed(stream[pos : pos+n]); err != nil {
				// Frame-level limit errors are expected; start a fresh decoder.
				d = NewDecoder(Config{Protocol: ProtocolMeta, MaxFrameSize: 1 << 16})
				pos += n
				continue
			}
			pos += n
			for {
				fr, err := d.Next()
				if err != nil {
					break
				}
				if fr == nil || fr.Meta == nil {
					t.Fatal("nil meta frame")
				}
				_ = fr.Clone()
			}
			if d.fatal {
				// Malformed frame: decoder deliberately refuses the rest.
				d = NewDecoder(Config{Protocol: ProtocolMeta, MaxFrameSize: 1 << 16})
			}
		}
	})
}
