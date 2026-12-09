package rmcp

import "encoding/binary"

// Wire constants for RMCP (ASF 2.0) and RMCP+ (IPMI v2.0 section 13).
const (
	// RMCPVersion is the only legal RMCP Version value (0x06). It is
	// numerically equal to the ASF Message Class code, which is exactly why a
	// decoder must validate the two fields independently.
	RMCPVersion byte = 0x06

	// RMCPReservedByte is the required RMCP Reserved value.
	RMCPReservedByte byte = 0x00

	// DefaultUDPPort is the RMCP/RMCP+ UDP port (623 / 0x026F).
	DefaultUDPPort uint16 = 623

	// ClassACKFlag marks an RMCP ACK message in the Message Class byte (bit 7).
	ClassACKFlag byte = 0x80
	// ClassReservedMask selects the reserved Message Class bits 6:5.
	ClassReservedMask byte = 0x60
	// ClassCodeMask selects the 5-bit Message Class code (bits 4:0).
	ClassCodeMask byte = 0x1F

	// ASFEnterpriseNumber is the DMTF/ASF IANA PEN (4542, 0x000011BE).
	ASFEnterpriseNumber uint32 = 0x000011BE

	// ASF message types used by the mandatory RMCP presence exchange.
	ASFTypePingRequest  byte = 0x80
	ASFTypePingResponse byte = 0x81

	// SessionHeaderSize is the RMCP+ session header length after the 4-byte
	// RMCP header: AuthType/Format (1) + Payload Type (1) + Session ID (4) +
	// Session Sequence Number (4) + Payload Length (2).
	SessionHeaderSize = 12

	// FixedHeaderSize is RMCP header plus RMCP+ session header (16 bytes).
	FixedHeaderSize = 4 + SessionHeaderSize

	// AuthTypeNone is the AuthType/Format value used by RMCP+ packets; session
	// security is negotiated by RAKP and signalled by the Payload Type flags.
	AuthTypeNone byte = 0x00

	// PayloadEncryptFlag is the Payload Type byte encryption flag (bit 7).
	PayloadEncryptFlag byte = 0x80
	// PayloadAuthFlag is the Payload Type byte authentication/integrity flag
	// (bit 6); it means an Integrity Data trailer is present.
	PayloadAuthFlag byte = 0x40
	// PayloadTypeMask selects the 6-bit Payload Type number (bits 5:0).
	PayloadTypeMask byte = 0x3F

	// NextHeaderIPMI is the mandated Next Header value in the RMCP+ integrity
	// trailer (the IPMI/RMCP+ RMCP class code).
	NextHeaderIPMI byte = 0x07

	// IntegrityPadFill is the mandated fill byte for Integrity Pad octets.
	IntegrityPadFill byte = 0xFF

	// AESBlockSize is the block size of the standard IPMI confidentiality
	// algorithm AES-CBC-128.
	AESBlockSize = 16
	// MaxConfidentialityPadLength is the largest legal Confidentiality Pad
	// Length for a 16-byte block cipher (the Pad Length byte itself completes
	// the final block, so the pad count never exceeds blockSize-1).
	MaxConfidentialityPadLength = AESBlockSize - 1

	// MaxDatagramSize bounds allocation for one RMCP message (UDP payloads are
	// at most 65535 bytes; the extra headroom covers stream framing).
	MaxDatagramSize = 1 << 20
)

// Standard integrity tag lengths produced by the IPMI v2.0 integrity
// algorithms. HMAC-SHA1-96 and HMAC-SHA256-128 both truncate to 12 bytes;
// HMAC-MD5-128 produces 16 bytes. The extra values support full-hash variants.
var StandardIntegrityTagLengths = []int{12, 16, 20, 32}

// ClassCode is the 5-bit RMCP Message Class code (bits 4:0 of the class byte).
type ClassCode uint8

const (
	// ClassASF identifies an ASF/RMCP payload (class code 6). The raw class
	// byte for a normal ASF message is 0x06 -- the same numeric value as
	// RMCPVersion, which is the source of the version/class confusion this
	// package guards against.
	ClassASF ClassCode = 0x06
	// ClassIPMI identifies an IPMI / RMCP+ payload (class code 7).
	ClassIPMI ClassCode = 0x07
	// ClassOEM identifies an OEM-defined RMCP payload (class code 8).
	ClassOEM ClassCode = 0x08
)

// Known reports whether c is a class code defined by the RMCP specification.
func (c ClassCode) Known() bool {
	switch c {
	case ClassASF, ClassIPMI, ClassOEM:
		return true
	default:
		return false
	}
}

// String returns the protocol name of the class code.
func (c ClassCode) String() string {
	switch c {
	case ClassASF:
		return "ASF"
	case ClassIPMI:
		return "IPMI/RMCP+"
	case ClassOEM:
		return "OEM"
	default:
		return "reserved"
	}
}

// PayloadType is the 6-bit RMCP+ Payload Type number.
type PayloadType uint8

const (
	// PayloadIPMI carries an IPMI message (the common session payload).
	PayloadIPMI PayloadType = 0x00
	// PayloadSOL carries Serial-over-LAN data.
	PayloadSOL PayloadType = 0x01

	// PayloadOpenSessionRequest is RMCP+ Open Session Request (0x10).
	PayloadOpenSessionRequest PayloadType = 0x10
	// PayloadOpenSessionResponse is RMCP+ Open Session Response (0x11).
	PayloadOpenSessionResponse PayloadType = 0x11
	// PayloadRAKP1 is RAKP Message 1 (0x12).
	PayloadRAKP1 PayloadType = 0x12
	// PayloadRAKP2 is RAKP Message 2 (0x13).
	PayloadRAKP2 PayloadType = 0x13
	// PayloadRAKP3 is RAKP Message 3 (0x14).
	PayloadRAKP3 PayloadType = 0x14
	// PayloadRAKP4 is RAKP Message 4 (0x15).
	PayloadRAKP4 PayloadType = 0x15
	// PayloadCloseSessionRequest is RMCP+ Close Session Request (0x16).
	PayloadCloseSessionRequest PayloadType = 0x16
	// PayloadCloseSessionResponse is RMCP+ Close Session Response (0x17).
	PayloadCloseSessionResponse PayloadType = 0x17
)

// Known reports whether p is a payload type number assigned by IPMI v2.0.
func (p PayloadType) Known() bool {
	switch p {
	case PayloadIPMI, PayloadSOL,
		PayloadOpenSessionRequest, PayloadOpenSessionResponse,
		PayloadRAKP1, PayloadRAKP2, PayloadRAKP3, PayloadRAKP4,
		PayloadCloseSessionRequest, PayloadCloseSessionResponse:
		return true
	default:
		return false
	}
}

// Setup reports whether p is a session-establishment payload (Open Session or
// RAKP). These messages are exchanged before session keys exist and therefore
// must not carry the encryption/authentication flag bits at the RMCP+ layer.
func (p PayloadType) Setup() bool {
	return p >= PayloadOpenSessionRequest && p <= PayloadRAKP4
}

// String returns the canonical name of the payload type.
func (p PayloadType) String() string {
	switch p {
	case PayloadIPMI:
		return "IPMI"
	case PayloadSOL:
		return "SOL"
	case PayloadOpenSessionRequest:
		return "Open Session Request"
	case PayloadOpenSessionResponse:
		return "Open Session Response"
	case PayloadRAKP1:
		return "RAKP Message 1"
	case PayloadRAKP2:
		return "RAKP Message 2"
	case PayloadRAKP3:
		return "RAKP Message 3"
	case PayloadRAKP4:
		return "RAKP Message 4"
	case PayloadCloseSessionRequest:
		return "Close Session Request"
	case PayloadCloseSessionResponse:
		return "Close Session Response"
	default:
		return "unknown"
	}
}

// RMCPHeader is the 4-byte RMCP header decoded from a datagram.
type RMCPHeader struct {
	// Version is the RMCP Version byte; validated to RMCPVersion (0x06).
	Version uint8
	// Reserved is the RMCP Reserved byte; validated to 0x00 in strict mode.
	Reserved uint8
	// Sequence is the RMCP Sequence Number. 0xFF conventionally requests no
	// RMCP ACK; values 0..254 roll over normally.
	Sequence uint8
	// ClassByte is the raw Message Class byte as received.
	ClassByte uint8
	// ACK is true when bit 7 of ClassByte is set (RMCP ACK message).
	ACK bool
	// Class is the decoded 5-bit class code.
	Class ClassCode
}

// AppendTo serializes the RMCP header onto dst and returns the result.
func (h RMCPHeader) AppendTo(dst []byte) []byte {
	classByte := byte(h.Class) & ClassCodeMask
	if h.ACK {
		classByte |= ClassACKFlag
	}
	return append(dst, RMCPVersion, h.Reserved, h.Sequence, classByte)
}

// ASFMessage is the decoded ASF RMCP payload (class 6).
type ASFMessage struct {
	// Enterprise is the IANA Enterprise Number (ASF = 4542).
	Enterprise uint32
	// Type is the ASF Message Type (0x80 Ping Request, 0x81 Ping Response).
	Type uint8
	// Tag is the ASF Message Tag used to match requests and responses.
	Tag uint8
	// Reserved is the ASF reserved byte (must be 0x00 in strict mode).
	Reserved uint8
	// Data is the ASF message data field of length DataLength.
	Data []byte
}

// AppendTo serializes the 9-byte ASF header followed by Data.
func (m *ASFMessage) AppendTo(dst []byte) []byte {
	dst = appendUint32BE(dst, m.Enterprise)
	dst = append(dst, m.Type, m.Tag, m.Reserved)
	dst = appendUint16BE(dst, uint16(len(m.Data)))
	dst = append(dst, m.Data...)
	return dst
}

// SessionHeader is the 12-byte RMCP+ session header following the RMCP header.
type SessionHeader struct {
	// AuthType is the AuthType/Format byte (offset 4); RMCP+ uses 0x00.
	AuthType uint8
	// PayloadTypeByte is the raw Payload Type byte including E/A flags.
	PayloadTypeByte uint8
	// Encrypted is the 0x80 flag (confidentiality enabled).
	Encrypted bool
	// Authenticated is the 0x40 flag (integrity trailer present).
	Authenticated bool
	// PayloadType is the decoded 6-bit payload type number.
	PayloadType PayloadType
	// SessionID is the RMCP+ Session ID (0 for Open Session Request).
	SessionID uint32
	// Sequence is the RMCP+ Session Sequence Number.
	Sequence uint32
	// PayloadLength is the declared length of the bytes following this header
	// (the payload area that starts at datagram offset FixedHeaderSize).
	PayloadLength uint16
}

// FlagsByte returns the Payload Type byte with the current E/A flags encoded.
func (s *SessionHeader) FlagsByte() uint8 {
	b := byte(s.PayloadType) & PayloadTypeMask
	if s.Encrypted {
		b |= PayloadEncryptFlag
	}
	if s.Authenticated {
		b |= PayloadAuthFlag
	}
	return b
}

// AppendTo serializes the 12-byte session header, substituting payloadLength
// for the Payload Length field.
func (s *SessionHeader) AppendTo(dst []byte, payloadLength int) []byte {
	dst = append(dst, s.AuthType, s.FlagsByte())
	dst = appendUint32BE(dst, s.SessionID)
	dst = appendUint32BE(dst, s.Sequence)
	dst = appendUint16BE(dst, uint16(payloadLength))
	return dst
}

// SecurityFrame is the decoded RMCP+ security trailer and the protected data
// region. All slices alias the parsed datagram; they are read-only.
type SecurityFrame struct {
	// Encrypted mirrors the Payload Type encryption flag.
	Encrypted bool
	// Authenticated mirrors the Payload Type authentication flag.
	Authenticated bool

	// Data is the payload region immediately before the Integrity Pad. It is
	// the plaintext application payload for unencrypted packets, or the
	// ciphertext (including Confidentiality Pad/Length) for encrypted ones.
	Data []byte
	// DataLength is len(Data).
	DataLength int

	// IntegrityPadLength is the declared Integrity Pad Length value.
	IntegrityPadLength uint8
	// IntegrityPad is the declared pad bytes (mandated 0xFF fill).
	IntegrityPad []byte
	// NextHeader is the trailer Next Header byte (validated as 0x07).
	NextHeader uint8
	// IntegrityData is the trailing MAC/AuthCode bytes.
	IntegrityData []byte
	// IntegrityTagLength is the number of bytes consumed as Integrity Data.
	IntegrityTagLength int

	// Offsets are relative to the start of the RMCP+ payload area
	// (datagram offset FixedHeaderSize).
	PadStart      int
	PadLenPos     int
	NextHeaderPos int
	TagStart      int

	// ConfidentialityBlockSize is the block size used for alignment checks;
	// zero means no confidentiality alignment was enforced.
	ConfidentialityBlockSize int
}

// Packet is the fully decoded RMCP message.
type Packet struct {
	// Raw is the complete datagram bytes passed to Parse (may be nil for
	// packets constructed in memory before encoding).
	Raw []byte

	// RMCP is the decoded RMCP header.
	RMCP RMCPHeader

	// ASF is non-nil for normal class-6 ASF messages.
	ASF *ASFMessage

	// Session is non-nil for normal class-7 RMCP+ messages.
	Session *SessionHeader

	// Payload is the RMCP payload area. For RMCP+ it has exactly
	// Session.PayloadLength bytes and starts at offset FixedHeaderSize.
	Payload []byte

	// Security is non-nil when the authentication flag is set; it describes
	// the integrity trailer closure.
	Security *SecurityFrame

	// Body is the innermost content after stripping the integrity trailer:
	// equal to Security.Data for authenticated packets, otherwise Payload.
	// For encrypted packets it is the ciphertext region; decrypt and call
	// UnpadConfidentiality on the result.
	Body []byte
}

// IsASF reports whether the packet is an ASF (class 6) message.
func (p *Packet) IsASF() bool { return p != nil && p.ASF != nil }

// IsRMCPPlus reports whether the packet is an RMCP+ (class 7) session message.
func (p *Packet) IsRMCPPlus() bool { return p != nil && p.Session != nil }

// IntegrityCovered returns the exact byte range covered by the IPMI integrity
// algorithm: starting at the AuthType/Format field (datagram offset 4) and
// ending immediately before the Integrity Data/AuthCode field. It returns nil
// for packets without an integrity trailer or without retained Raw bytes.
func (p *Packet) IntegrityCovered() []byte {
	if p == nil || p.Security == nil || len(p.Raw) == 0 {
		return nil
	}
	end := FixedHeaderSize + p.Security.TagStart
	if end > len(p.Raw) || 4 > end {
		return nil
	}
	return p.Raw[4:end]
}

func appendUint16BE(dst []byte, v uint16) []byte {
	var buf [2]byte
	binary.BigEndian.PutUint16(buf[:], v)
	return append(dst, buf[:]...)
}

func appendUint32BE(dst []byte, v uint32) []byte {
	var buf [4]byte
	binary.BigEndian.PutUint32(buf[:], v)
	return append(dst, buf[:]...)
}

func readUint16BE(b []byte) uint16 { return binary.BigEndian.Uint16(b) }
func readUint32BE(b []byte) uint32 { return binary.BigEndian.Uint32(b) }
