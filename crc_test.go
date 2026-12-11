package cyphal

import "testing"

func TestCRC16CCITTFalseKnownVector(t *testing.T) {
	if got := CRC16CCITTFalse([]byte("123456789")); got != 0x29B1 {
		t.Fatalf("CRC = %#04x, want 0x29b1", got)
	}
}

func TestCRC16Incremental(t *testing.T) {
	data := []byte("Cyphal/CAN transfer CRC")
	full := CRC16CCITTFalse(data)
	part := CRC16CCITTFalseUpdate(0xFFFF, data[:3])
	part = CRC16CCITTFalseUpdate(part, data[3:11])
	part = CRC16CCITTFalseUpdate(part, data[11:])
	if part != full {
		t.Fatalf("incremental CRC = %#04x, want %#04x", part, full)
	}
}
