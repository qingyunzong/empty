package c37118

import "testing"

// Standard CRC-16/CCITT-FALSE check vector.
func TestCRCCCITTCheckVector(t *testing.T) {
	if got := crcCCITT([]byte("123456789")); got != 0x29B1 {
		t.Fatalf("crcCCITT check vector = %#04x, want 0x29B1", got)
	}
}
