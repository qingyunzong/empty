package fix44_test

import (
	"errors"
	"io"
	"testing"

	"prescreen.local/ps-e60d364dfe/fix44"
)

func FuzzDecode(f *testing.F) {
	f.Add([]byte("8=FIX.4.4\x019=10\x0135=D\x0111=X\x0110=000\x01"))
	f.Add([]byte("9=3\x0135=D\x0110=000\x01"))
	f.Add([]byte{0x00, 0x01, '8', '=', 'F', 'I', 'X', 0x01, 0xff})
	f.Fuzz(func(t *testing.T, data []byte) {
		_, _ = fix44.Decode(data)
		_, _ = fix44.Decode(data, fix44.WithAllowMissingBeginString())
	})
}

func FuzzStreamDecoderByteWrites(f *testing.F) {
	f.Add([]byte("8=FIX.4.4\x019=10\x0135=D\x0111=X\x0110=000\x01"))
	f.Fuzz(func(t *testing.T, data []byte) {
		decoder := fix44.NewStreamDecoder()
		for _, value := range data {
			if err := decoder.Feed([]byte{value}); err != nil {
				return
			}
		}
		if err := decoder.Close(); err != nil {
			t.Fatal(err)
		}
		for {
			message, err := decoder.Next()
			if err == nil {
				if message == nil {
					t.Fatal("nil message with nil error")
				}
				continue
			}
			if errors.Is(err, io.EOF) || errors.Is(err, fix44.ErrNeedMore) {
				return
			}
		}
	})
}
