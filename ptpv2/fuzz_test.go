package ptpv2_test

import (
	"testing"

	"prescreen.local/ps-c827910a5b/ptpv2"
)

func FuzzDecodeMessage(f *testing.F) {
	f.Add([]byte{0x10, 0x02, 0x00, 0x2c, 0x00, 0x00, 0x00, 0x00})
	f.Add([]byte{0x00, 0x02, 0x00, 0x40, 0x01})
	f.Add([]byte{0x00, 0x02, 0x00, 0x31, 0x00, 0x03, 0x00, 0x01, 0xaa})

	f.Fuzz(func(t *testing.T, data []byte) {
		message, err := ptpv2.DecodeMessage(data)
		if err == nil && message == nil {
			t.Fatal("DecodeMessage returned nil message and nil error")
		}
		if err == nil {
			if _, encodeErr := ptpv2.EncodeMessage(message); encodeErr != nil {
				t.Fatalf("decoded valid message cannot be encoded: %v", encodeErr)
			}
		}

		decoder := ptpv2.MustNewStreamDecoder()
		_, _ = decoder.Feed(data)
		_, _ = decoder.Finish()
	})
}
