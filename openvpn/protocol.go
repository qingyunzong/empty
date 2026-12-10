package openvpn

import (
	"encoding/binary"
	"errors"
	"fmt"
)

const (
	LengthPrefixSize = 2
	SessionIDSize    = 8
	PeerIDSize       = 3
	AckIDSize        = 4
	ControlIDSize    = 4
	MaxAckCount      = 1<<8 - 1
	MaxPeerID        = 1<<24 - 1
	MaxTCPPayload    = 1<<16 - 1
)

var (
	ErrEmptyFrame       = errors.New("openvpn: empty inner frame")
	ErrTruncatedFrame   = errors.New("openvpn: truncated OpenVPN frame")
	ErrFrameTooLarge    = errors.New("openvpn: TCP frame length exceeds limit")
	ErrInvalidKeyID     = errors.New("openvpn: key_id must fit in low 3 bits")
	ErrInvalidOpcode    = errors.New("openvpn: opcode must fit in high 5 bits")
	ErrAckArrayTooLarge = errors.New("openvpn: packet_id_array_len must be uint8")
	ErrPeerIDTooLarge   = errors.New("openvpn: P_DATA_V2 peer ID must fit in 24 bits")
	ErrNilFrame         = errors.New("openvpn: nil frame")
)

type Opcode uint8

const (
	OpPDataV1                   Opcode = 1
	OpPControlHardResetClientV2 Opcode = 3
	OpPControlHardResetServerV2 Opcode = 4
	OpPControlSoftResetV1       Opcode = 5
	OpPControlV1                Opcode = 6
	OpPAckV1                    Opcode = 7
	OpPDataV2                   Opcode = 9
)

func (op Opcode) String() string {
	switch op {
	case OpPDataV1:
		return "P_DATA_V1"
	case OpPControlHardResetClientV2:
		return "P_CONTROL_HARD_RESET_CLIENT_V2"
	case OpPControlHardResetServerV2:
		return "P_CONTROL_HARD_RESET_SERVER_V2"
	case OpPControlSoftResetV1:
		return "P_CONTROL_SOFT_RESET_V1"
	case OpPControlV1:
		return "P_CONTROL_V1"
	case OpPAckV1:
		return "P_ACK_V1"
	case OpPDataV2:
		return "P_DATA_V2"
	default:
		return fmt.Sprintf("UNKNOWN_OPCODE(%d)", uint8(op))
	}
}

func (op Opcode) IsData() bool {
	return op == OpPDataV1 || op == OpPDataV2
}

func (op Opcode) IsACK() bool {
	return op == OpPAckV1
}

func (op Opcode) IsControl() bool {
	switch op {
	case OpPControlHardResetClientV2,
		OpPControlHardResetServerV2,
		OpPControlSoftResetV1,
		OpPControlV1:
		return true
	default:
		return false
	}
}

func (op Opcode) IsHardReset() bool {
	return op == OpPControlHardResetClientV2 || op == OpPControlHardResetServerV2
}

type Frame struct {
	Opcode          Opcode
	KeyID           uint8
	SessionID       [SessionIDSize]byte
	AckIDs          []uint32
	RemoteSessionID [SessionIDSize]byte
	ControlPacketID uint32
	PeerID          uint32
	HeaderSize      int
	Payload         []byte
	Raw             []byte
}

func (f *Frame) WireFirstByte() byte {
	return byte(f.Opcode)<<3 | f.KeyID
}

func (f *Frame) HasRemoteSession() bool {
	return len(f.AckIDs) > 0
}

func (f *Frame) ControlSequence() (uint64, bool) {
	if f == nil || !f.Opcode.IsControl() {
		return 0, false
	}
	return uint64(f.ControlPacketID), true
}

func ParseFrame(raw []byte) (*Frame, error) {
	frame := &Frame{}
	if err := ParseFrameInto(raw, frame); err != nil {
		return nil, err
	}
	return frame, nil
}

func ParseFrameInto(raw []byte, frame *Frame) error {
	if frame == nil {
		return ErrNilFrame
	}
	if len(raw) == 0 {
		return ErrEmptyFrame
	}

	first := raw[0]
	reusedAckIDs := frame.AckIDs[:0]
	*frame = Frame{}
	frame.Raw = raw
	frame.Opcode = Opcode(first >> 3)
	frame.KeyID = first & 0x07
	frame.AckIDs = reusedAckIDs

	switch frame.Opcode {
	case OpPDataV1:
		frame.HeaderSize = 1
		frame.Payload = raw[1:]
		return nil

	case OpPDataV2:
		if len(raw) < 1+PeerIDSize {
			return fmt.Errorf("%w: P_DATA_V2 requires %d-byte peer ID", ErrTruncatedFrame, PeerIDSize)
		}
		frame.PeerID = uint32(raw[1])<<16 | uint32(raw[2])<<8 | uint32(raw[3])
		frame.HeaderSize = 1 + PeerIDSize
		frame.Payload = raw[frame.HeaderSize:]
		return nil

	case OpPControlHardResetClientV2,
		OpPControlHardResetServerV2,
		OpPControlSoftResetV1,
		OpPControlV1,
		OpPAckV1:
		if len(raw) < 1+SessionIDSize+1 {
			return fmt.Errorf("%w: reliable header requires session ID and ACK length", ErrTruncatedFrame)
		}

		copy(frame.SessionID[:], raw[1:1+SessionIDSize])
		ackCount := int(raw[1+SessionIDSize])
		pos := 1 + SessionIDSize + 1
		ackBytes := ackCount * AckIDSize
		if ackBytes > len(raw)-pos {
			return fmt.Errorf("%w: %d ACK packet IDs require %d bytes", ErrTruncatedFrame, ackCount, ackBytes)
		}

		if ackCount > 0 {
			if cap(frame.AckIDs) < ackCount {
				frame.AckIDs = make([]uint32, 0, ackCount)
			}
			frame.AckIDs = frame.AckIDs[:0]
			for index := 0; index < ackCount; index++ {
				frame.AckIDs = append(frame.AckIDs, binary.BigEndian.Uint32(raw[pos:]))
				pos += AckIDSize
			}

			if len(raw)-pos < SessionIDSize {
				return fmt.Errorf("%w: remote session ID is required when ACK array is non-empty", ErrTruncatedFrame)
			}
			copy(frame.RemoteSessionID[:], raw[pos:pos+SessionIDSize])
			pos += SessionIDSize
		}

		if frame.Opcode == OpPAckV1 {
			frame.HeaderSize = pos
			frame.Payload = raw[pos:]
			return nil
		}

		if len(raw)-pos < ControlIDSize {
			return fmt.Errorf("%w: control packet ID is missing after ACK header", ErrTruncatedFrame)
		}
		frame.ControlPacketID = binary.BigEndian.Uint32(raw[pos:])
		pos += ControlIDSize
		frame.HeaderSize = pos
		frame.Payload = raw[pos:]
		return nil

	default:
		frame.HeaderSize = 1
		frame.Payload = raw[1:]
		return nil
	}
}

func DecodeFrame(raw []byte) (*Frame, error) {
	return ParseFrame(raw)
}

func AppendInnerFrame(dst []byte, frame *Frame) ([]byte, error) {
	if frame == nil {
		return dst, ErrNilFrame
	}
	if uint8(frame.Opcode) > 0x1f {
		return dst, fmt.Errorf("%w: %d", ErrInvalidOpcode, uint8(frame.Opcode))
	}
	if frame.KeyID > 0x07 {
		return dst, fmt.Errorf("%w: %d", ErrInvalidKeyID, frame.KeyID)
	}

	switch frame.Opcode {
	case OpPDataV1:
		dst = append(dst, frame.WireFirstByte())
		dst = append(dst, frame.Payload...)
		return dst, nil

	case OpPDataV2:
		if frame.PeerID > MaxPeerID {
			return dst, fmt.Errorf("%w: %d", ErrPeerIDTooLarge, frame.PeerID)
		}
		dst = append(dst, frame.WireFirstByte())
		dst = append(dst,
			byte(frame.PeerID>>16),
			byte(frame.PeerID>>8),
			byte(frame.PeerID),
		)
		dst = append(dst, frame.Payload...)
		return dst, nil

	case OpPControlHardResetClientV2,
		OpPControlHardResetServerV2,
		OpPControlSoftResetV1,
		OpPControlV1,
		OpPAckV1:
		ackCount := len(frame.AckIDs)
		if ackCount > MaxAckCount {
			return dst, fmt.Errorf("%w: %d", ErrAckArrayTooLarge, ackCount)
		}

		dst = append(dst, frame.WireFirstByte())
		dst = append(dst, frame.SessionID[:]...)
		dst = append(dst, byte(ackCount))

		for _, ackID := range frame.AckIDs {
			var encoded [AckIDSize]byte
			binary.BigEndian.PutUint32(encoded[:], ackID)
			dst = append(dst, encoded[:]...)
		}

		if ackCount > 0 {
			dst = append(dst, frame.RemoteSessionID[:]...)
		}

		if frame.Opcode.IsControl() {
			var encoded [ControlIDSize]byte
			binary.BigEndian.PutUint32(encoded[:], frame.ControlPacketID)
			dst = append(dst, encoded[:]...)
		}

		dst = append(dst, frame.Payload...)
		return dst, nil

	default:
		dst = append(dst, frame.WireFirstByte())
		dst = append(dst, frame.Payload...)
		return dst, nil
	}
}

func AppendTCPFrame(dst []byte, frame *Frame) ([]byte, error) {
	innerStart := len(dst) + LengthPrefixSize
	dst = append(dst, 0, 0)
	dst, err := AppendInnerFrame(dst, frame)
	if err != nil {
		return dst, err
	}
	innerLength := len(dst) - innerStart
	if innerLength > MaxTCPPayload {
		return dst, fmt.Errorf("%w: %d", ErrFrameTooLarge, innerLength)
	}
	binary.BigEndian.PutUint16(dst[innerStart-LengthPrefixSize:innerStart], uint16(innerLength))
	return dst, nil
}

func EncodeFrame(frame *Frame) ([]byte, error) {
	return AppendTCPFrame(nil, frame)
}

func AppendTCPBytes(dst, inner []byte) ([]byte, error) {
	if len(inner) > MaxTCPPayload {
		return dst, fmt.Errorf("%w: %d", ErrFrameTooLarge, len(inner))
	}
	var prefix [LengthPrefixSize]byte
	binary.BigEndian.PutUint16(prefix[:], uint16(len(inner)))
	dst = append(dst, prefix[:]...)
	dst = append(dst, inner...)
	return dst, nil
}
