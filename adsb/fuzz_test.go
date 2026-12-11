package adsb

import "testing"

func FuzzDecodeAndStream(f *testing.F) {
	f.Add(mustHex(f, knownKLMFrame))
	f.Add(mustHex(f, cprEvenFrame))
	f.Add(mustHex(f, cprOddFrame))
	f.Add([]byte{0x8D, 0x48, 0x40})
	f.Add([]byte{0x58, 0x12})

	f.Fuzz(func(t *testing.T, data []byte) {
		frame, err := DecodeFrame(data)
		if err == nil && (frame == nil || !frame.CRCValid) {
			t.Fatalf("valid-looking decode returned frame=%+v err=%v", frame, err)
		}

		decoder := NewStreamDecoder()
		results := decoder.Feed(data)
		for _, result := range results {
			if result.Frame == nil && result.Err == nil {
				t.Fatal("stream result has neither frame nor error")
			}
		}
		_ = decoder.Finish()
		_ = CRC24(data)
	})
}
