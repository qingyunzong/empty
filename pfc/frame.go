package pfc

// IEEE 802.1Qbb priority-based flow control (PFC) frame codec.
//
// A PFC frame is a MAC Control frame:
//
//	6  octets  destination MAC (01-80-C2-00-00-01)
//	6  octets  source MAC
//	2  octets  EtherType (0x8808)
//	2  octets  MAC Control opcode (0x0101)
//	2  octets  class enable vector (only the low eight bits are used)
//	16 octets  eight big-endian pause-time fields
//	26 octets  zero padding
//	4  octets  Ethernet FCS
//
// The resulting frame is exactly 64 octets, including the FCS.

import (
	"encoding/binary"
	"errors"
	"fmt"
	"hash/crc32"
	"strconv"
	"strings"
	"time"
)

const (
	// PFCEtherType is the IEEE 802.3 MAC Control EtherType.
	PFCEtherType uint16 = 0x8808
	// PFCOpcode is the PFC MAC Control opcode.
	PFCOpcode uint16 = 0x0101
	// PFCClassCount is the number of traffic classes/priorities.
	PFCClassCount = 8
	// PFCFrameSize is the complete PFC frame size, including the FCS.
	PFCFrameSize = 64
	// PFCFrameWithoutFCS is the frame size before the four-octet FCS.
	PFCFrameWithoutFCS = PFCFrameSize - 4
	// PauseQuantaBits is the number of bits represented by one pause quantum.
	PauseQuantaBits = 512
)

// MAC is a 48-bit Ethernet address.
type MAC [6]byte

// PFCMulticastMAC is the standard destination address for PFC frames.
var PFCMulticastMAC = MAC{0x01, 0x80, 0xc2, 0x00, 0x00, 0x01}

// String formats an Ethernet address as aa:bb:cc:dd:ee:ff.
func (m MAC) String() string {
	return fmt.Sprintf("%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5])
}

// IsZero reports whether the address is the all-zero address.
func (m MAC) IsZero() bool {
	return m == MAC{}
}

// ParseMAC parses an aa:bb:cc:dd:ee:ff address.
func ParseMAC(s string) (MAC, error) {
	var m MAC
	parts := strings.Split(s, ":")
	if len(parts) != 6 {
		return m, fmt.Errorf("pfc: invalid MAC %q", s)
	}
	for i, part := range parts {
		if len(part) != 2 {
			return m, fmt.Errorf("pfc: invalid MAC octet %q", part)
		}
		v, err := strconv.ParseUint(part, 16, 8)
		if err != nil {
			return m, fmt.Errorf("pfc: invalid MAC octet %q", part)
		}
		m[i] = byte(v)
	}
	return m, nil
}

// PFCFrame is the decoded content of an IEEE 802.1Qbb PFC frame.
//
// ClassEnable is a bit mask: bit n enables the pause time in PauseTime[n].
// A zero pause time with the corresponding enable bit set is an XON/resume
// indication.
type PFCFrame struct {
	Dst         MAC
	Src         MAC
	ClassEnable uint8
	PauseTime   [PFCClassCount]uint16
}

// NewPFCFrame returns a PFC frame with the standard multicast destination and
// no enabled classes.
func NewPFCFrame(src MAC) PFCFrame {
	return PFCFrame{
		Dst: PFCMulticastMAC,
		Src: src,
	}
}

// ClassEnabled reports whether pause time for tc is enabled.
func (f PFCFrame) ClassEnabled(tc int) bool {
	if tc < 0 || tc >= PFCClassCount {
		return false
	}
	return f.ClassEnable&(1<<uint(tc)) != 0
}

// SetClassPause enables tc and stores its pause time.
func (f *PFCFrame) SetClassPause(tc int, quanta uint16) {
	if tc < 0 || tc >= PFCClassCount {
		return
	}
	f.ClassEnable |= 1 << uint(tc)
	f.PauseTime[tc] = quanta
}

// ClearClass removes tc from the class enable vector.
func (f *PFCFrame) ClearClass(tc int) {
	if tc < 0 || tc >= PFCClassCount {
		return
	}
	f.ClassEnable &^= 1 << uint(tc)
	f.PauseTime[tc] = 0
}

// MarshalBinary encodes the frame as exactly 64 octets including FCS.
func (f PFCFrame) MarshalBinary() ([]byte, error) {
	return MarshalPFC(f)
}

// UnmarshalBinary decodes and validates a complete 64-octet PFC frame.
func (f *PFCFrame) UnmarshalBinary(data []byte) error {
	decoded, err := ParsePFC(data)
	if err != nil {
		return err
	}
	*f = decoded
	return nil
}

// MarshalPFC encodes a PFC frame as exactly 64 octets including FCS.
//
// The destination address defaults to PFCMulticastMAC when left zero.
func MarshalPFC(f PFCFrame) ([]byte, error) {
	dst := f.Dst
	if dst.IsZero() {
		dst = PFCMulticastMAC
	}
	if dst != PFCMulticastMAC {
		return nil, fmt.Errorf("pfc: destination %s, want %s", dst, PFCMulticastMAC)
	}
	frame := make([]byte, PFCFrameSize)
	copy(frame[0:6], dst[:])
	copy(frame[6:12], f.Src[:])
	binary.BigEndian.PutUint16(frame[12:14], PFCEtherType)
	binary.BigEndian.PutUint16(frame[14:16], PFCOpcode)
	// The class enable vector is a two-octet field, but only P[7]..P[0] are
	// defined. The high octet is reserved and must be zero.
	binary.BigEndian.PutUint16(frame[16:18], uint16(f.ClassEnable))
	for tc := 0; tc < PFCClassCount; tc++ {
		binary.BigEndian.PutUint16(frame[18+2*tc:20+2*tc], f.PauseTime[tc])
	}
	// frame[34:60] is zero padding.
	fcs := crc32.ChecksumIEEE(frame[:PFCFrameWithoutFCS])
	binary.LittleEndian.PutUint32(frame[PFCFrameWithoutFCS:], fcs)
	return frame, nil
}

// ParsePFC decodes and strictly validates a complete 64-octet PFC frame.
//
// Validation covers the length, destination multicast address, EtherType,
// opcode, reserved class-vector octet, zero padding, and Ethernet FCS.
func ParsePFC(frame []byte) (PFCFrame, error) {
	var f PFCFrame
	if len(frame) != PFCFrameSize {
		return f, fmt.Errorf("pfc: frame length %d, want %d", len(frame), PFCFrameSize)
	}
	copy(f.Dst[:], frame[0:6])
	copy(f.Src[:], frame[6:12])
	if f.Dst != PFCMulticastMAC {
		return f, fmt.Errorf("pfc: destination %s, want %s", f.Dst, PFCMulticastMAC)
	}
	if got := binary.BigEndian.Uint16(frame[12:14]); got != PFCEtherType {
		return f, fmt.Errorf("pfc: EtherType 0x%04x, want 0x%04x", got, PFCEtherType)
	}
	if got := binary.BigEndian.Uint16(frame[14:16]); got != PFCOpcode {
		return f, fmt.Errorf("pfc: opcode 0x%04x, want 0x%04x", got, PFCOpcode)
	}
	vector := binary.BigEndian.Uint16(frame[16:18])
	if vector > 0x00ff {
		return f, fmt.Errorf("pfc: reserved class-vector bits set: 0x%04x", vector)
	}
	f.ClassEnable = uint8(vector)
	for tc := 0; tc < PFCClassCount; tc++ {
		f.PauseTime[tc] = binary.BigEndian.Uint16(frame[18+2*tc : 20+2*tc])
	}
	for i := 34; i < PFCFrameWithoutFCS; i++ {
		if frame[i] != 0 {
			return f, fmt.Errorf("pfc: nonzero padding at octet %d", i)
		}
	}
	wantFCS := crc32.ChecksumIEEE(frame[:PFCFrameWithoutFCS])
	if gotFCS := binary.LittleEndian.Uint32(frame[PFCFrameWithoutFCS:]); gotFCS != wantFCS {
		return f, fmt.Errorf("pfc: FCS 0x%08x, want 0x%08x", gotFCS, wantFCS)
	}
	return f, nil
}

// EncodePFC is an alias for MarshalPFC.
func EncodePFC(f PFCFrame) ([]byte, error) { return MarshalPFC(f) }

// DecodePFC is an alias for ParsePFC.
func DecodePFC(frame []byte) (PFCFrame, error) { return ParsePFC(frame) }

// PauseDuration converts a pause time in quanta to wall-clock duration at the
// given link rate. One quantum is 512 bit times. The result is rounded up to
// the next nanosecond so a receiver never resumes early due to rounding.
func PauseDuration(quanta uint16, linkRateBitsPerSec uint64) (time.Duration, error) {
	if quanta == 0 {
		return 0, nil
	}
	qd, err := quantumDuration(linkRateBitsPerSec)
	if err != nil {
		return 0, err
	}
	return time.Duration(quanta) * qd, nil
}

// QuantumDuration returns the duration of one 512-bit pause quantum.
func QuantumDuration(linkRateBitsPerSec uint64) (time.Duration, error) {
	return quantumDuration(linkRateBitsPerSec)
}

func quantumDuration(linkRateBitsPerSec uint64) (time.Duration, error) {
	if linkRateBitsPerSec == 0 {
		return 0, errors.New("pfc: link rate must be positive")
	}
	const nsPerSecond = 1_000_000_000
	ns := (uint64(PauseQuantaBits)*nsPerSecond + linkRateBitsPerSec - 1) / linkRateBitsPerSec
	if ns < 1 {
		ns = 1
	}
	return time.Duration(ns), nil
}
