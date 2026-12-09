package openvpnframe

import "fmt"

// First-byte layout constants, matching OpenVPN's P_OPCODE_SHIFT /
// P_KEY_ID_MASK definitions.
const (
	// OpcodeShift is the bit position of the 5-bit opcode field.
	OpcodeShift = 3
	// KeyIDMask masks the low 3 bits carrying the key ID.
	KeyIDMask uint8 = 0x07
	// OpcodeFieldMask masks the 5 opcode bits after shifting.
	OpcodeFieldMask = 0x1F
)

// Opcode is the 5-bit OpenVPN packet opcode carried in the high bits of the
// first byte.
type Opcode uint8

// Known OpenVPN opcodes (values are the on-wire opcode numbers, not the
// shifted first-byte values).
const (
	OpcodeHardResetClientV1 Opcode = 1
	OpcodeHardResetServerV1 Opcode = 2
	OpcodeSoftResetV1       Opcode = 3
	OpcodeControlV1         Opcode = 4
	OpcodeAckV1             Opcode = 5
	OpcodeDataV1            Opcode = 6
	OpcodeHardResetClientV2 Opcode = 7
	OpcodeHardResetServerV2 Opcode = 8
	OpcodeDataV2            Opcode = 9
	OpcodeExitV1            Opcode = 10
)

// OpcodeClass selects the header layout used by an opcode.
type OpcodeClass uint8

const (
	// ClassUnknown is an opcode outside the known table.
	ClassUnknown OpcodeClass = iota
	// ClassControl uses the 8-byte session ID + Packet-ID + ACK array +
	// 8-byte remote session ID layout.
	ClassControl
	// ClassData uses the data-channel layout (P_DATA_V1: first byte only;
	// P_DATA_V2: first byte plus a 4-byte peer session ID).
	ClassData
)

// Known reports whether the opcode is in the OpenVPN opcode table.
func (o Opcode) Known() bool {
	switch o {
	case OpcodeHardResetClientV1, OpcodeHardResetServerV1, OpcodeSoftResetV1,
		OpcodeControlV1, OpcodeAckV1, OpcodeDataV1,
		OpcodeHardResetClientV2, OpcodeHardResetServerV2, OpcodeDataV2,
		OpcodeExitV1:
		return true
	default:
		return false
	}
}

// Class returns the header layout class for the opcode.
func (o Opcode) Class() OpcodeClass {
	switch o {
	case OpcodeHardResetClientV1, OpcodeHardResetServerV1, OpcodeSoftResetV1,
		OpcodeControlV1, OpcodeAckV1, OpcodeHardResetClientV2,
		OpcodeHardResetServerV2, OpcodeExitV1:
		return ClassControl
	case OpcodeDataV1, OpcodeDataV2:
		return ClassData
	default:
		return ClassUnknown
	}
}

// Control reports whether the opcode carries the control/ACK header.
func (o Opcode) Control() bool { return o.Class() == ClassControl }

// Data reports whether the opcode is a data-channel opcode.
func (o Opcode) Data() bool { return o.Class() == ClassData }

// String returns the canonical OpenVPN opcode name.
func (o Opcode) String() string {
	switch o {
	case OpcodeHardResetClientV1:
		return "P_CONTROL_HARD_RESET_CLIENT_V1"
	case OpcodeHardResetServerV1:
		return "P_CONTROL_HARD_RESET_SERVER_V1"
	case OpcodeSoftResetV1:
		return "P_CONTROL_SOFT_RESET_V1"
	case OpcodeControlV1:
		return "P_CONTROL_V1"
	case OpcodeAckV1:
		return "P_ACK_V1"
	case OpcodeDataV1:
		return "P_DATA_V1"
	case OpcodeHardResetClientV2:
		return "P_CONTROL_HARD_RESET_CLIENT_V2"
	case OpcodeHardResetServerV2:
		return "P_CONTROL_HARD_RESET_SERVER_V2"
	case OpcodeDataV2:
		return "P_DATA_V2"
	case OpcodeExitV1:
		return "P_CONTROL_EXIT_V1"
	default:
		return fmt.Sprintf("UNKNOWN_OPCODE(%d)", uint8(o))
	}
}

// FirstByte encodes an opcode and key ID into the wire first byte. The key ID
// is masked to its low 3 bits; the opcode occupies the high 5 bits.
func FirstByte(opcode Opcode, keyID uint8) byte {
	return byte(uint8(opcode)<<OpcodeShift) | (keyID & KeyIDMask)
}

// ParseFirstByte extracts the opcode and key ID from a wire first byte. The
// extraction itself is layout-only and never fails for a present byte; use
// Opcode.Known/Class to validate the opcode value.
func ParseFirstByte(first byte) (Opcode, uint8) {
	return Opcode((first >> OpcodeShift) & OpcodeFieldMask), first & KeyIDMask
}
