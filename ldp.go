// Package ldp implements dependency-free streaming encoding, decoding and
// boundary verification for the Label Distribution Protocol defined in
// RFC 5036.
//
// The package is intentionally built only on the Go standard library.  Its
// decoder works on arbitrary io.Reader chunk boundaries, validates the PDU,
// message and TLV length chains before advancing, and represents unknown
// mandatory protocol points explicitly instead of silently dropping them.
package ldp

import (
	"errors"
	"fmt"
)

// Wire and protocol constants.  Length fields follow RFC 5036's encodings:
//
//   - PDU Length excludes the two Version bytes and the two PDU Length bytes.
//   - Message Length excludes the two type/flag bytes and the two Message
//     Length bytes; it contains Message ID plus parameters.
//   - TLV Length is the length of the Value field only.
const (
	Version1 uint16 = 1

	versionSize          = 2
	lengthFieldSize      = 2
	pduPrefixSize        = versionSize + lengthFieldSize
	ldpIdentifierSize    = 4
	labelSpaceIDSize     = 2
	pduFixedHeaderSize   = pduPrefixSize + ldpIdentifierSize + labelSpaceIDSize
	pduLengthMinimum     = ldpIdentifierSize + labelSpaceIDSize
	messageHeaderSize    = 4
	messageIDSize        = 4
	messageLengthMinimum = messageIDSize
	tlvHeaderSize        = 4

	maxUint16         = 1<<16 - 1
	maxPDULengthValue = maxUint16
	// MaxPDUFrameSize is the largest possible on-wire PDU: four prefix
	// bytes plus a 16-bit PDU Length value.
	MaxPDUFrameSize = pduPrefixSize + maxPDULengthValue
)

// Message type and flag bits in the first two bytes of an LDP message.
const (
	MessageUnknownFlag  uint16 = 0x8000
	MessageTypeMask     uint16 = 0x7fff
	MessageTypeReserved uint16 = 0x0000

	MessageNotification      uint16 = 0x0001
	MessageHello             uint16 = 0x0100
	MessageInitialization    uint16 = 0x0200
	MessageKeepAlive         uint16 = 0x0201
	MessageAddress           uint16 = 0x0300
	MessageAddressWithdraw   uint16 = 0x0301
	MessageLabelMapping      uint16 = 0x0400
	MessageLabelRequest      uint16 = 0x0401
	MessageLabelAbortRequest uint16 = 0x0402
	MessageLabelWithdraw     uint16 = 0x0403
	MessageLabelRelease      uint16 = 0x0404
)

// TLV type and flag bits in the first two bytes of an LDP TLV.
const (
	TLVUnknownFlag uint16 = 0x8000
	TLVForwardFlag uint16 = 0x4000
	TLVTypeMask    uint16 = 0x3fff

	TLVFEC                     uint16 = 0x0100
	TLVAddressList             uint16 = 0x0101
	TLVLabel                   uint16 = 0x0200
	TLVLabelRequestID          uint16 = 0x0201
	TLVStatus                  uint16 = 0x0300
	TLVCommonHelloParameters   uint16 = 0x0400
	TLVIPv4TransportAddress    uint16 = 0x0401
	TLVConfigurationSequence   uint16 = 0x0402
	TLVIPv6TransportAddress    uint16 = 0x0403
	TLVCommonSessionParameters uint16 = 0x0500
)

// Sentinel errors allow callers to classify failures with errors.Is.
var (
	ErrTruncated               = errors.New("ldp: truncated frame")
	ErrBadVersion              = errors.New("ldp: unsupported protocol version")
	ErrBadPDULength            = errors.New("ldp: invalid PDU length")
	ErrBadMessageLength        = errors.New("ldp: invalid message length")
	ErrBadTLVLength            = errors.New("ldp: invalid TLV length")
	ErrUnknownMandatoryMessage = errors.New("ldp: unknown mandatory message (U bit clear)")
	ErrUnknownMandatoryTLV     = errors.New("ldp: unknown mandatory TLV (U bit clear)")
	ErrTrailingData            = errors.New("ldp: trailing bytes after complete PDU")
	ErrInvalidConfiguration    = errors.New("ldp: invalid decoder configuration")
	ErrEncodedLengthOverflow   = errors.New("ldp: encoded length exceeds uint16 range")
)

// ProtocolError describes a wire or policy violation with its structural
// stage and stream offset.  Offset is relative to the beginning of the byte
// stream supplied to a streaming decoder or ParseBytes family; ParsePDU uses
// the beginning of its input slice.
type ProtocolError struct {
	Kind     error
	Cause    error
	Stage    string
	Offset   int
	Expected int
	Actual   int
	Type     uint16
	Detail   string
}

// Error implements error.
func (e *ProtocolError) Error() string {
	msg := "ldp: " + e.Stage
	if e.Offset >= 0 {
		msg += fmt.Sprintf(" at byte offset %d", e.Offset)
	}
	if e.Expected != 0 || e.Actual != 0 {
		msg += fmt.Sprintf(" (expected %d, actual %d)", e.Expected, e.Actual)
	}
	if e.Type != 0 {
		msg += fmt.Sprintf(" (type 0x%04x)", e.Type)
	}
	if e.Detail != "" {
		msg += ": " + e.Detail
	}
	if e.Kind != nil {
		msg += " [" + e.Kind.Error() + "]"
	}
	return msg
}

// Unwrap exposes the classified sentinel and any underlying read failure.
func (e *ProtocolError) Unwrap() error {
	if e.Cause != nil {
		return errors.Join(e.Kind, e.Cause)
	}
	return e.Kind
}

// Error is an alias for ProtocolError for callers that prefer the shorter
// name.
type Error = ProtocolError

func protocolError(kind error, stage string, offset int, detail string) *ProtocolError {
	return &ProtocolError{Kind: kind, Stage: stage, Offset: offset, Detail: detail}
}

func lengthError(kind error, stage string, offset, expected, actual int) *ProtocolError {
	return &ProtocolError{
		Kind:     kind,
		Stage:    stage,
		Offset:   offset,
		Expected: expected,
		Actual:   actual,
		Detail:   "declared length crosses its enclosing boundary",
	}
}

// UnknownPolicy controls how structurally valid but unrecognized type codes
// are treated when their RFC behavior bit is clear.  Codes with the Unknown
// bit set are always retained as ignorable optional objects.
type UnknownPolicy int

const (
	// UnknownStrict rejects unknown message/TLV codes whose U bit is clear.
	// This is the verification-safe default required for monitoring a
	// hostile byte stream.
	UnknownStrict UnknownPolicy = iota
	// UnknownPermissive preserves unknown codes in the decoded result and
	// leaves policy decisions to the caller.  All length and boundary checks
	// remain enforced.
	UnknownPermissive
)

// NestPolicy decides whether a parsed TLV Value should itself be decoded as a
// sequence of TLVs.  The depth starts at zero for top-level message TLVs.
type NestPolicy func(tlv *TLV, depth int) bool

// Config contains decoder and verifier behavior.  The zero value is not used
// directly; DefaultConfig supplies safe defaults.
type Config struct {
	UnknownMessages UnknownPolicy
	UnknownTLVs     UnknownPolicy
	MaxPDUFrame     int
	NestTLVs        NestPolicy
}

// DefaultConfig returns strict unknown-mandatory handling and the RFC 16-bit
// maximum PDU frame size.
func DefaultConfig() Config {
	return Config{
		UnknownMessages: UnknownStrict,
		UnknownTLVs:     UnknownStrict,
		MaxPDUFrame:     MaxPDUFrameSize,
	}
}

// Option configures a parser or streaming decoder.
type Option func(*Config)

// WithUnknownPermissive keeps unknown U=0 messages and TLVs in the result
// instead of returning ErrUnknownMandatoryMessage or ErrUnknownMandatoryTLV.
func WithUnknownPermissive() Option {
	return func(cfg *Config) {
		cfg.UnknownMessages = UnknownPermissive
		cfg.UnknownTLVs = UnknownPermissive
	}
}

// WithUnknownMessagePolicy sets the policy for unknown message types.
func WithUnknownMessagePolicy(policy UnknownPolicy) Option {
	return func(cfg *Config) { cfg.UnknownMessages = policy }
}

// WithUnknownTLVPolicy sets the policy for unknown TLV types.
func WithUnknownTLVPolicy(policy UnknownPolicy) Option {
	return func(cfg *Config) { cfg.UnknownTLVs = policy }
}

// WithMaxPDUFrameBytes rejects declared PDU frames larger than n bytes.  The
// protocol maximum is MaxPDUFrameSize.  This can lower the bounded working
// set for a monitoring deployment.
func WithMaxPDUFrameBytes(n int) Option {
	return func(cfg *Config) { cfg.MaxPDUFrame = n }
}

// WithNestedTLVs enables recursive TLV-sequence parsing for TLVs selected by
// policy.  Recursive parsing still uses each child's declared length and the
// parent Value boundary.
func WithNestedTLVs(policy NestPolicy) Option {
	return func(cfg *Config) { cfg.NestTLVs = policy }
}

// NestAllTLVs is a NestPolicy that recursively decodes every TLV value.  It
// is useful for explicit deep audits of self-describing containers; fixed
// binary TLV values should instead use NestTLVTypes.
func NestAllTLVs(*TLV, int) bool { return true }

// NestTLVTypes returns a NestPolicy for the given 14-bit TLV type codes.
func NestTLVTypes(types ...uint16) NestPolicy {
	selected := make(map[uint16]struct{}, len(types))
	for _, typ := range types {
		selected[typ&TLVTypeMask] = struct{}{}
	}
	return func(tlv *TLV, _ int) bool {
		_, ok := selected[tlv.Type]
		return ok
	}
}

func resolveConfig(options []Option) (Config, error) {
	cfg := DefaultConfig()
	for _, option := range options {
		if option != nil {
			option(&cfg)
		}
	}
	if cfg.MaxPDUFrame < pduFixedHeaderSize || cfg.MaxPDUFrame > MaxPDUFrameSize {
		return cfg, fmt.Errorf("%w: MaxPDUFrame must be in [%d, %d]",
			ErrInvalidConfiguration, pduFixedHeaderSize, MaxPDUFrameSize)
	}
	if cfg.UnknownMessages != UnknownStrict && cfg.UnknownMessages != UnknownPermissive {
		return cfg, fmt.Errorf("%w: unknown message policy", ErrInvalidConfiguration)
	}
	if cfg.UnknownTLVs != UnknownStrict && cfg.UnknownTLVs != UnknownPermissive {
		return cfg, fmt.Errorf("%w: unknown TLV policy", ErrInvalidConfiguration)
	}
	return cfg, nil
}

// PDU is one RFC 5036 LDP PDU.  Raw references the exact input frame when
// produced by ParsePDU or a decoder; callers that retain decoded values beyond
// a reusable zero-copy source should copy the byte slices they need.
type PDU struct {
	Version       uint16
	Length        uint16
	LDPIdentifier [ldpIdentifierSize]byte
	LabelSpaceID  uint16
	Messages      []*Message
	Raw           []byte
	Offset        int
}

// IdentifierString renders the six-byte LDP Identifier as router-id:space.
func (p *PDU) IdentifierString() string {
	return formatLDPIdentifier(p.LDPIdentifier, p.LabelSpaceID)
}

// Message is one LDP message inside a PDU.  Type is the 15-bit type code
// without the U flag; TypeFlags preserves the original 16-bit field.
type Message struct {
	Offset     int
	Raw        []byte
	TypeFlags  uint16
	Unknown    bool
	Type       uint16
	Length     uint16
	MessageID  uint32
	Parameters []byte
	TLVs       []TLV
}

// WireSize returns the complete encoded message size in bytes.
func (m *Message) WireSize() int { return messageHeaderSize + int(m.Length) }

// TypeName returns the registered RFC 5036 name or a stable unknown label.
func (m *Message) TypeName() string { return MessageTypeName(m.Type) }

// TLV is one Type-Length-Value object in a message or nested TLV sequence.
// Type is the 14-bit code without U/F flags; TypeFlags preserves the raw
// first two bytes.
type TLV struct {
	Offset    int
	Raw       []byte
	TypeFlags uint16
	Unknown   bool
	Forward   bool
	Type      uint16
	Length    uint16
	Value     []byte
	Children  []TLV
}

// WireSize returns the complete encoded TLV size in bytes.
func (t *TLV) WireSize() int { return tlvHeaderSize + int(t.Length) }

// TypeName returns the registered RFC 5036 name or a stable unknown label.
func (t *TLV) TypeName() string { return TLVTypeName(t.Type) }

func formatLDPIdentifier(identifier [4]byte, space uint16) string {
	return fmt.Sprintf("%d.%d.%d.%d:%d",
		identifier[0], identifier[1], identifier[2], identifier[3], space)
}

var knownMessageTypes = map[uint16]string{
	MessageTypeReserved:      "Reserved",
	MessageNotification:      "Notification",
	MessageHello:             "Hello",
	MessageInitialization:    "Initialization",
	MessageKeepAlive:         "KeepAlive",
	MessageAddress:           "Address",
	MessageAddressWithdraw:   "AddressWithdraw",
	MessageLabelMapping:      "LabelMapping",
	MessageLabelRequest:      "LabelRequest",
	MessageLabelAbortRequest: "LabelAbortRequest",
	MessageLabelWithdraw:     "LabelWithdraw",
	MessageLabelRelease:      "LabelRelease",
}

var knownTLVTypes = map[uint16]string{
	TLVFEC:                     "FEC",
	TLVAddressList:             "AddressList",
	TLVLabel:                   "Label",
	TLVLabelRequestID:          "LabelRequestID",
	TLVStatus:                  "Status",
	TLVCommonHelloParameters:   "CommonHelloParameters",
	TLVIPv4TransportAddress:    "IPv4TransportAddress",
	TLVConfigurationSequence:   "ConfigurationSequenceNumber",
	TLVIPv6TransportAddress:    "IPv6TransportAddress",
	TLVCommonSessionParameters: "CommonSessionParameters",
}

// MessageTypeName returns a human-readable RFC 5036 message type name.
func MessageTypeName(typ uint16) string {
	if name, ok := knownMessageTypes[typ&MessageTypeMask]; ok {
		return name
	}
	return fmt.Sprintf("UnknownMessage(0x%03x)", typ&MessageTypeMask)
}

// TLVTypeName returns a human-readable RFC 5036 TLV type name.
func TLVTypeName(typ uint16) string {
	if name, ok := knownTLVTypes[typ&TLVTypeMask]; ok {
		return name
	}
	return fmt.Sprintf("UnknownTLV(0x%03x)", typ&TLVTypeMask)
}

func isKnownMessageType(typ uint16) bool {
	_, ok := knownMessageTypes[typ&MessageTypeMask]
	return ok
}

func isKnownTLVType(typ uint16) bool {
	_, ok := knownTLVTypes[typ&TLVTypeMask]
	return ok
}
