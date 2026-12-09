package drda

import "encoding/binary"

const (
	// HeaderSize is the fixed DSS header size: LL(2), Magic(1), Format(1), RC(2).
	HeaderSize = 6

	// Magic is the DRDA DSS/DDM identifier byte.
	Magic byte = 0xD0

	// MinDSSLength includes the complete six-byte DSSHDR.
	MinDSSLength = HeaderSize

	// MinDDMObjectLength is LL(2) plus CP(2). The LL value includes itself and CP.
	MinDDMObjectLength = 4

	// MaxDSSLength is the largest value representable by the two-byte DSS LL.
	MaxDSSLength = 0xFFFF

	// ExtendedLengthMarker selects the package's explicit extended DDM length form.
	// The marker is followed by a four-byte big-endian total object length.
	ExtendedLengthMarker uint16 = 0xFFFF

	// ExtendedLengthPrefixSize is marker LL(2) + extended length(4).
	ExtendedLengthPrefixSize = 6

	// ExtendedDDMHeaderSize adds CP(2) to the extended length prefix.
	ExtendedDDMHeaderSize = ExtendedLengthPrefixSize + 2
)

// FormatFlag are the high nibble bits of DSSFMT.
type FormatFlag uint8

const (
	FlagReserved        FormatFlag = 0x80
	FlagChained         FormatFlag = 0x40
	FlagContinue        FormatFlag = 0x20
	FlagSameCorrelation FormatFlag = 0x10
	FormatTypeMask      FormatFlag = 0x0F
)

// DSSType is the low nibble of DSSFMT.
type DSSType uint8

const (
	DSSUnknown               DSSType = 0x00
	DSSRequest               DSSType = 0x01 // RQSDSS
	DSSReply                 DSSType = 0x02 // RPYDSS
	DSSObject                DSSType = 0x03 // OBJDSS
	DSSObjectNoReplyRequired DSSType = 0x05 // OBJDSS with no reply required
)

// Flags returns the parsed format flags.
type Flags = FormatFlag

// Chained reports whether more DSS linkage is indicated by this header.
func (f FormatFlag) Chained() bool { return f&FlagChained != 0 }

// Continue reports the continuation/error-continuation bit.
func (f FormatFlag) Continue() bool { return f&FlagContinue != 0 }

// SameCorrelation reports the same-correlation chain bit.
func (f FormatFlag) SameCorrelation() bool { return f&FlagSameCorrelation != 0 }

// Reserved reports the architected reserved high bit.
func (f FormatFlag) Reserved() bool { return f&FlagReserved != 0 }

// Type extracts the DSS type from the format byte.
func (f FormatFlag) Type() DSSType { return DSSType(f & FormatTypeMask) }

func (f FormatFlag) String() string {
	if f == 0 {
		return "none"
	}
	s := ""
	if f.Reserved() {
		s += "reserved|"
	}
	if f.Chained() {
		s += "chained|"
	}
	if f.Continue() {
		s += "continue|"
	}
	if f.SameCorrelation() {
		s += "same-correlation|"
	}
	return s[:len(s)-1]
}

// Frame is one complete DSS image and its structurally embedded DDM objects.
// All byte slices alias Raw unless a constructor explicitly copies them.
type Frame struct {
	// Raw is the exact wire bytes of the complete DSS, including DSSHDR.
	Raw []byte

	// Length is the DSS LL decoded from the first two bytes.
	Length uint16

	// Magic is always Magic for a successfully parsed frame.
	Magic byte

	// Format is the raw DSSFMT byte.
	Format byte

	// Flags is the high-nibble flag portion of Format.
	Flags FormatFlag

	// Type is the low-nibble DSS type.
	Type DSSType

	// CorrelationID is the two-byte RC field.
	CorrelationID uint16

	// Payload is Raw[HeaderSize:Length].
	Payload []byte

	// Objects are the DDM objects found in Payload.
	Objects []Object

	// Index is the zero-based position in a stream when produced by a decoder.
	Index int

	// Offset is the absolute byte offset of Raw in the originating stream.
	Offset int
}

// Object is one DDM command, reply, parameter, or nested object at the DSS
// payload boundary. The package verifies only the outer DDM framing here;
// recursive DDM parameters are intentionally left as Content.
type Object struct {
	// Offset is the object start relative to Frame.Raw.
	Offset int

	// Length is the complete on-wire object span. For the ordinary two-byte
	// form this equals LL, including LL and CP.
	Length int

	// LengthFieldSize is 2 for the ordinary LL form and 6 for the package's
	// explicit extended marker form.
	LengthFieldSize int

	// Extended reports whether the extended length prefix was used.
	Extended bool

	// ExtendedLength is the decoded four-byte length for extended objects.
	ExtendedLength uint64

	// CodePoint is the DDM CP immediately after the length field.
	CodePoint uint16

	// Raw is the exact object bytes inside Frame.Raw.
	Raw []byte

	// Content is the object bytes after LL/extended-length and CP.
	Content []byte
}

// Header returns the six-byte DSS header as a newly allocated slice.
func (f *Frame) Header() []byte {
	if f == nil || len(f.Raw) < HeaderSize {
		return nil
	}
	out := make([]byte, HeaderSize)
	copy(out, f.Raw[:HeaderSize])
	return out
}

// MarshalBinary returns the exact DSS wire representation. Parsed frames use
// Raw directly, which makes parse/encode round trips byte-identical.
func (f *Frame) MarshalBinary() ([]byte, error) {
	if f == nil {
		return nil, protocolError(CodeDSSLengthMismatch, 0, "nil frame")
	}
	if len(f.Raw) != 0 {
		out := make([]byte, len(f.Raw))
		copy(out, f.Raw)
		return out, nil
	}
	return f.build()
}

// Encode appends the frame to dst and returns the resulting slice.
func (f *Frame) Encode(dst []byte) ([]byte, error) {
	raw, err := f.MarshalBinary()
	if err != nil {
		return dst, err
	}
	return append(dst, raw...), nil
}

func (f *Frame) build() ([]byte, error) {
	if f.Length < MinDSSLength {
		return nil, protocolError(CodeDSSLengthTooShort, 0, "frame length must include DSSHDR")
	}
	if f.Magic != 0 && f.Magic != Magic {
		return nil, protocolError(CodeBadMagic, 2, "frame magic is not 0xD0")
	}
	if len(f.Payload) != int(f.Length)-HeaderSize {
		return nil, protocolError(CodeDSSLengthMismatch, 0, "payload length does not match Length-6")
	}
	out := make([]byte, f.Length)
	binary.BigEndian.PutUint16(out[0:2], f.Length)
	out[2] = Magic
	out[3] = f.Format
	binary.BigEndian.PutUint16(out[4:6], f.CorrelationID)
	copy(out[HeaderSize:], f.Payload)
	return out, nil
}

// NewFrame builds a canonical DSS frame from fields and DDM payload bytes.
// Format should already contain flags and type; use BuildFormat for convenience.
func NewFrame(format byte, correlationID uint16, payload []byte) *Frame {
	length := uint16(HeaderSize + len(payload))
	return &Frame{
		Length:        length,
		Magic:         Magic,
		Format:        format,
		Flags:         FormatFlag(format),
		Type:          FormatFlag(format).Type(),
		CorrelationID: correlationID,
		Payload:       payload,
	}
}

// BuildFormat combines flag bits and a DSS type into DSSFMT.
func BuildFormat(flags FormatFlag, dssType DSSType) byte {
	return byte(flags&^FormatTypeMask) | byte(dssType&DSSType(FormatTypeMask))
}

// EncodeFrame is a convenience wrapper around Frame.MarshalBinary.
func EncodeFrame(f *Frame) ([]byte, error) { return f.MarshalBinary() }
