package ccsds_test

import (
	"bytes"
	"testing"

	"prescreen.local/ps-1e74f9fd1f/ccsds"
)

func FuzzDecoderNoPanic(f *testing.F) {
	f.Add([]byte{0x00, 0x01, 0xC0, 0x01, 0x00, 0x00, 'x'})
	f.Add([]byte{0x20, 0x00, 0xC0, 0x00, 0xFF, 0xFF})
	f.Add([]byte{0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF})
	f.Fuzz(func(t *testing.T, raw []byte) {
		decoder := ccsds.NewDecoder(bytes.NewReader(raw))
		for {
			packet, err := decoder.Next()
			if err != nil {
				return
			}
			if packet == nil {
				t.Fatal("nil packet returned without error")
			}
		}
	})
}
