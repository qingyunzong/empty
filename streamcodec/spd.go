package streamcodec

import (
	"encoding/binary"
	"fmt"
)

const (
	// SPDSize is the exact byte length of a JEDEC DDR5 SPD frame.
	SPDSize = 1024

	// DRAMTypeDDR5 is the JEDEC DRAM device type code for DDR5 SDRAM.
	DRAMTypeDDR5 = 0x12

	spdBaseCRCEnd  = 510 // bytes [0,510) covered by base CRC
	spdBaseCRCLow  = 510 // base CRC stored little-endian at 510/511
	spdModCRCStart = 512 // bytes [512,1022) covered by module CRC
	spdModCRCEnd   = 1022
	spdModCRCLow   = 1022 // module CRC stored little-endian at 1022/1023
)

// SPD is a parsed and validated JEDEC DDR5 SPD binary configuration frame.
// The raw bytes are retained verbatim, so re-encoding is always lossless.
type SPD struct {
	Raw [SPDSize]byte
}

// ParseSPD validates a DDR5 SPD frame: exact length, DDR5 device type, and
// both CRC-16 checks (base configuration block and module-specific block).
// The input is copied; the function is safe for concurrent use.
func ParseSPD(b []byte) (*SPD, error) {
	if len(b) != SPDSize {
		return nil, fmt.Errorf("spd: %w: got %d bytes, want %d", ErrBadLength, len(b), SPDSize)
	}
	if b[2] != DRAMTypeDDR5 {
		return nil, fmt.Errorf("spd: %w: 0x%02x", ErrUnsupportedDRAM, b[2])
	}
	if got, want := crc16(b[:spdBaseCRCEnd]), binary.LittleEndian.Uint16(b[spdBaseCRCLow:]); got != want {
		return nil, fmt.Errorf("spd: %w: base block got 0x%04x, stored 0x%04x", ErrCRC, got, want)
	}
	if got, want := crc16(b[spdModCRCStart:spdModCRCEnd]), binary.LittleEndian.Uint16(b[spdModCRCLow:]); got != want {
		return nil, fmt.Errorf("spd: %w: module block got 0x%04x, stored 0x%04x", ErrCRC, got, want)
	}
	s := &SPD{}
	copy(s.Raw[:], b)
	return s, nil
}

// Bytes returns the raw 1024-byte SPD frame.
func (s *SPD) Bytes() []byte { return s.Raw[:] }

// Revision returns the SPD contents revision encoded in byte 1
// (high nibble major, low nibble minor).
func (s *SPD) Revision() (major, minor int) {
	return int(s.Raw[1] >> 4), int(s.Raw[1] & 0x0F)
}

// ModuleType returns the module type nibble of byte 3.
func (s *SPD) ModuleType() byte { return s.Raw[3] & 0x0F }

// SealCRCs recomputes and stores both CRC-16 values over the current Raw
// contents. Use it after modifying Raw to keep the frame valid.
func (s *SPD) SealCRCs() {
	binary.LittleEndian.PutUint16(s.Raw[spdBaseCRCLow:], crc16(s.Raw[:spdBaseCRCEnd]))
	binary.LittleEndian.PutUint16(s.Raw[spdModCRCLow:], crc16(s.Raw[spdModCRCStart:spdModCRCEnd]))
}
