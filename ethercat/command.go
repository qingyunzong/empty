package ethercat

// Command is the EtherCAT datagram command code (datagram header byte 1).
type Command uint8

// IEC 61158 / ETG.1000.6 defined command codes. 0x0F is reserved.
const (
	CmdNOP  Command = 0x00 // No operation
	CmdAPRD Command = 0x01 // Auto-increment physical read
	CmdAPWR Command = 0x02 // Auto-increment physical write
	CmdAPRW Command = 0x03 // Auto-increment physical read-write
	CmdFPRD Command = 0x04 // Configured physical read
	CmdFPWR Command = 0x05 // Configured physical write
	CmdFPRW Command = 0x06 // Configured physical read-write
	CmdBRD  Command = 0x07 // Broadcast read
	CmdBWR  Command = 0x08 // Broadcast write
	CmdBRW  Command = 0x09 // Broadcast read-write
	CmdLRD  Command = 0x0A // Logical read
	CmdLWR  Command = 0x0B // Logical write
	CmdLRW  Command = 0x0C // Logical read-write
	CmdARMW Command = 0x0D // Auto-increment read-multiple-write
	CmdFRMW Command = 0x0E // Configured read-multiple-write
)

// Frame and datagram wire sizes.
const (
	FrameHeaderLen    = 2
	DatagramHeaderLen = 10
	WKCLen            = 2
	MaxDataLen        = 2047 // 11-bit length field
	frameType         = 0x0001
	dcWindowStart     = 0x0900
	dcWindowEnd       = 0x0A00
)

var commandNames = [16]string{
	"NOP", "APRD", "APWR", "APRW", "FPRD", "FPWR", "FPRW", "BRD",
	"BWR", "BRW", "LRD", "LWR", "LRW", "ARMW", "FRMW", "RESERVED",
}

var hexNibble = [16]byte{
	'0', '1', '2', '3', '4', '5', '6', '7',
	'8', '9', 'A', 'B', 'C', 'D', 'E', 'F',
}

// Valid reports whether c is a defined command code (0x00-0x0E).
func (c Command) Valid() bool { return c <= CmdFRMW }

// String returns the canonical mnemonic, or Command(0xNN) for reserved codes.
func (c Command) String() string {
	if c <= CmdFRMW {
		return commandNames[c]
	}
	return "Command(0x" + string(hexNibble[c>>4]) + string(hexNibble[c&0x0F]) + ")"
}

// IsLogical reports whether the command uses 32-bit logical (FMMU) addressing.
func (c Command) IsLogical() bool { return c >= CmdLRD && c <= CmdLRW }

// IsAutoIncrement reports whether the command uses auto-increment physical addressing.
func (c Command) IsAutoIncrement() bool {
	return c == CmdAPRD || c == CmdAPWR || c == CmdAPRW || c == CmdARMW
}

// IsConfigured reports whether the command uses configured (station) physical addressing.
func (c Command) IsConfigured() bool {
	return c == CmdFPRD || c == CmdFPWR || c == CmdFPRW || c == CmdFRMW
}

// IsBroadcast reports whether the command uses broadcast physical addressing.
func (c Command) IsBroadcast() bool { return c >= CmdBRD && c <= CmdBRW }

// IsPhysical reports whether the command carries a 16-bit register offset
// (auto-increment, configured or broadcast families), as opposed to logical
// addressing or NOP.
func (c Command) IsPhysical() bool {
	return c.IsAutoIncrement() || c.IsConfigured() || c.IsBroadcast()
}

// Reads reports whether slaves perform a read side effect for the command.
func (c Command) Reads() bool {
	switch c {
	case CmdAPRD, CmdFPRD, CmdBRD, CmdLRD,
		CmdAPRW, CmdFPRW, CmdBRW, CmdLRW,
		CmdARMW, CmdFRMW:
		return true
	default:
		return false
	}
}

// Writes reports whether slaves perform a write side effect for the command.
func (c Command) Writes() bool {
	switch c {
	case CmdAPWR, CmdFPWR, CmdBWR, CmdLWR,
		CmdAPRW, CmdFPRW, CmdBRW, CmdLRW,
		CmdARMW, CmdFRMW:
		return true
	default:
		return false
	}
}

// WKCIncrement returns the working-counter increment contributed by each
// successfully addressed slave: 0 for NOP, 1 for read-only or write-only
// commands, and 2 for read-write / read-multiple-write commands.
func (c Command) WKCIncrement() int {
	if c.Reads() && c.Writes() {
		return 2
	}
	if c.Reads() || c.Writes() {
		return 1
	}
	return 0
}

// ExpectedWKC derives the topology-bound working counter for participants
// successfully addressed slaves. The boolean is false when the product
// overflows the 16-bit WKC field.
func ExpectedWKC(c Command, participants int) (uint16, bool) {
	if participants < 0 {
		return 0, false
	}
	v := uint64(participants) * uint64(c.WKCIncrement())
	if v > 0xFFFF {
		return 0, false
	}
	return uint16(v), true
}
