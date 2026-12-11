// Package adsb provides streaming codec for 56-bit and 112-bit Mode-S /
// ADS-B frames carried in binary capture streams.
//
// The package is intentionally allocation-light on the decode path and all
// parsing functions defend against truncated, mismatched and corrupt input.
package adsb

import (
	"errors"
	"fmt"
	"strings"
)

const (
	// ShortFrameBits is the length of a DF 0..15 Mode-S reply.
	ShortFrameBits = 56
	// LongFrameBits is the length of a DF 16..31 Mode-S reply.
	LongFrameBits = 112

	// ShortFrameBytes is ShortFrameBits / 8.
	ShortFrameBytes = 7
	// LongFrameBytes is LongFrameBits / 8.
	LongFrameBytes = 14
	// MaxFrameBytes is the largest supported frame size.
	MaxFrameBytes = LongFrameBytes

	// CRCPolynomial is the Mode-S/ADS-B CRC-24 generator without its implicit
	// x^24 term: 0x1FFF409 is the complete degree-24 polynomial.
	CRCPolynomial uint32 = 0x00FFF409
	// CRCSize is the number of trailing parity bytes.
	CRCSize = 3

	// CPRWidth is the number of bits in each compact position coordinate.
	CPRWidth = 17
	// CPRModulus is 2^CPRWidth.
	CPRModulus = 1 << CPRWidth
)

var (
	// ErrEmptyFrame is returned when no bytes are available.
	ErrEmptyFrame = errors.New("adsb: empty Mode-S frame")
	// ErrNilFrame is returned by Frame.Decode on a nil receiver.
	ErrNilFrame = errors.New("adsb: nil Frame receiver")
	// ErrFrameLength is returned for a byte length other than 7 or 14.
	ErrFrameLength = errors.New("adsb: unsupported Mode-S frame length")
	// ErrDFLengthMismatch is returned when DF class and byte length disagree.
	ErrDFLengthMismatch = errors.New("adsb: DF downlink format conflicts with frame length")
	// ErrTruncated is returned when a frame ends before its expected length.
	ErrTruncated = errors.New("adsb: truncated Mode-S frame")
	// ErrCRC is returned when the CRC-24 remainder of a complete frame is nonzero.
	ErrCRC = errors.New("adsb: Mode-S CRC-24 remainder is nonzero")
	// ErrInvalidDF is returned when an encoded DF is outside the five-bit range.
	ErrInvalidDF = errors.New("adsb: DF must be in 0..31")
	// ErrInvalidBody is returned when a non-parity body has the wrong length.
	ErrInvalidBody = errors.New("adsb: invalid frame body length")
)

// Error describes a rejected or partially decoded Mode-S frame.
type Error struct {
	// Kind is one of the package sentinel errors.
	Kind error
	// DF is the extracted five-bit downlink format, when a first byte exists.
	DF uint8
	// ExpectedBytes is the length implied by DF or the operation.
	ExpectedBytes int
	// ActualBytes is the supplied byte count.
	ActualBytes int
	// CRC is the computed CRC-24 remainder.
	CRC uint32
	// Offset is the frame start in a stream, when known.
	Offset int64
}

func (e *Error) Error() string {
	var builder strings.Builder
	if e.Kind != nil {
		builder.WriteString(e.Kind.Error())
	} else {
		builder.WriteString("adsb: invalid Mode-S frame")
	}
	if e.DF != 0 || e.ExpectedBytes != 0 || e.ActualBytes != 0 || e.CRC != 0 {
		fmt.Fprintf(&builder, " [df=%d", e.DF)
		if e.ExpectedBytes > 0 {
			fmt.Fprintf(&builder, " expected=%d bytes", e.ExpectedBytes)
		}
		if e.ActualBytes > 0 {
			fmt.Fprintf(&builder, " actual=%d bytes", e.ActualBytes)
		}
		if e.CRC != 0 {
			fmt.Fprintf(&builder, " crc=0x%06X", e.CRC)
		}
		if e.Offset >= 0 {
			fmt.Fprintf(&builder, " offset=%d", e.Offset)
		}
		builder.WriteByte(']')
	}
	return builder.String()
}

// Unwrap exposes the sentinel error for errors.Is and errors.As.
func (e *Error) Unwrap() error { return e.Kind }

func frameError(kind error, df uint8, expected, actual int) *Error {
	return &Error{Kind: kind, DF: df, ExpectedBytes: expected, ActualBytes: actual, Offset: -1}
}

// Frame is a decoded Mode-S frame. Data contains exactly Length valid bytes in
// its first Length positions.
type Frame struct {
	// DF is the five-bit downlink format.
	DF uint8
	// Length is the frame length in bytes (7 or 14).
	Length int
	// Data is the complete frame, including the three CRC parity bytes.
	Data [MaxFrameBytes]byte
	// Parity is the big-endian 24-bit trailing checksum field.
	Parity uint32
	// CRC is the CRC-24 remainder calculated over the complete frame.
	CRC uint32
	// CRCValid reports whether CRC is zero.
	CRCValid bool
}

// Raw returns the complete frame bytes. The returned slice aliases the Frame.
func (f *Frame) Raw() []byte {
	if f == nil {
		return nil
	}
	return f.Data[:f.Length]
}

// Body returns all bytes except the trailing 24-bit parity field.
func (f *Frame) Body() []byte {
	if f == nil || f.Length < CRCSize {
		return nil
	}
	return f.Data[:f.Length-CRCSize]
}

// ICAO24 returns the 24-bit address in bytes 2..4 for the common DF 11,
// DF 17 and DF 18 formats. It returns false for other layouts.
func (f *Frame) ICAO24() (uint32, bool) {
	if f == nil || f.Length < ShortFrameBytes {
		return 0, false
	}
	if f.DF != 11 && f.DF != 17 && f.DF != 18 {
		return 0, false
	}
	return uint32(f.Data[1])<<16 | uint32(f.Data[2])<<8 | uint32(f.Data[3]), true
}

// FrameBytesForDF returns 7 for DF 0..15 and 14 for DF 16..31.
func FrameBytesForDF(df uint8) int {
	if df < 16 {
		return ShortFrameBytes
	}
	return LongFrameBytes
}

// FrameBitsForDF returns 56 for DF 0..15 and 112 for DF 16..31.
func FrameBitsForDF(df uint8) int {
	return FrameBytesForDF(df) * 8
}

var crcTable [256]uint32

func init() {
	for index := 0; index < 256; index++ {
		remainder := uint32(index) << 16
		for bit := 0; bit < 8; bit++ {
			if remainder&0x00800000 != 0 {
				remainder = ((remainder << 1) ^ CRCPolynomial) & 0x00FFFFFF
			} else {
				remainder = (remainder << 1) & 0x00FFFFFF
			}
		}
		crcTable[index] = remainder
	}
}

// CRC24 returns the Mode-S CRC-24 remainder for data.
//
// Processing a complete codeword that already contains its CRC in the final
// three bytes yields zero for a valid frame.
func CRC24(data []byte) uint32 {
	remainder := uint32(0)
	for _, value := range data {
		remainder = ((remainder << 8) & 0x00FFFFFF) ^
			crcTable[byte(remainder>>16)^value]
	}
	return remainder
}

// VerifyCRC reports whether data is a complete frame with a zero CRC remainder.
func VerifyCRC(data []byte) bool {
	return len(data) >= CRCSize && CRC24(data) == 0
}

// DecodeFrame parses and validates one complete frame. A non-nil Frame is
// returned together with an error when the input has recognizable shape but
// fails CRC validation; callers must treat a non-nil error as authoritative.
func DecodeFrame(data []byte) (*Frame, error) {
	frame := new(Frame)
	if err := frame.Decode(data); err != nil {
		return frame, err
	}
	return frame, nil
}

// Decode parses data into the receiver and validates length class and CRC.
// It is safe to reuse a Frame across calls to avoid allocations.
func (f *Frame) Decode(data []byte) error {
	if f == nil {
		return ErrNilFrame
	}
	if len(data) == 0 {
		f.reset()
		return frameError(ErrEmptyFrame, 0, 0, 0)
	}

	df := data[0] >> 3
	expected := FrameBytesForDF(df)
	actual := len(data)

	if (df < 16 && actual == LongFrameBytes) || (df >= 16 && actual == ShortFrameBytes) {
		f.fill(data, df, actual)
		return &Error{
			Kind:          ErrDFLengthMismatch,
			DF:            df,
			ExpectedBytes: expected,
			ActualBytes:   actual,
			CRC:           CRC24(data),
			Offset:        -1,
		}
	}
	if actual != ShortFrameBytes && actual != LongFrameBytes {
		f.fill(data, df, actual)
		kind := ErrFrameLength
		if actual < expected {
			kind = ErrTruncated
		}
		return frameError(kind, df, expected, actual)
	}
	if actual != expected {
		f.fill(data, df, actual)
		return frameError(ErrDFLengthMismatch, df, expected, actual)
	}

	remainder := CRC24(data)
	f.fill(data, df, actual)
	f.CRC = remainder
	f.Parity = uint32(data[actual-CRCSize])<<16 |
		uint32(data[actual-CRCSize+1])<<8 |
		uint32(data[actual-CRCSize+2])
	f.CRCValid = remainder == 0
	if remainder != 0 {
		return &Error{
			Kind:          ErrCRC,
			DF:            df,
			ExpectedBytes: expected,
			ActualBytes:   actual,
			CRC:           remainder,
			Offset:        -1,
		}
	}
	return nil
}

func (f *Frame) reset() {
	f.DF = 0
	f.Length = 0
	f.Parity = 0
	f.CRC = 0
	f.CRCValid = false
	for index := range f.Data {
		f.Data[index] = 0
	}
}

func (f *Frame) fill(data []byte, df uint8, length int) {
	f.DF = df
	f.Length = length
	f.Parity = 0
	f.CRC = 0
	f.CRCValid = false
	copy(f.Data[:], data)
}

// EncodeFrame builds a CRC-protected frame from body, the bytes preceding the
// 24-bit parity field. body must contain 4 bytes for DF 0..15 or 11 bytes for
// DF 16..31. The DF bits in body[0] are replaced by df<<3 while its low three
// bits (for example the CA field) are preserved.
func EncodeFrame(df uint8, body []byte) ([]byte, error) {
	expectedBody, err := bodyLengthForDF(df)
	if err != nil {
		return nil, err
	}
	if len(body) != expectedBody {
		return nil, &Error{Kind: ErrInvalidBody, DF: df, ExpectedBytes: expectedBody, ActualBytes: len(body), Offset: -1}
	}
	output := make([]byte, expectedBody+CRCSize)
	if _, err := EncodeFrameInto(output, df, body); err != nil {
		return nil, err
	}
	return output, nil
}

// EncodeFrameInto writes the encoded frame into dst and returns the used slice.
// dst must have at least FrameBytesForDF(df) bytes.
func EncodeFrameInto(dst []byte, df uint8, body []byte) ([]byte, error) {
	frameLength := FrameBytesForDF(df)
	expectedBody := frameLength - CRCSize
	if df > 31 {
		return nil, frameError(ErrInvalidDF, df, frameLength, 0)
	}
	if len(body) != expectedBody {
		return nil, &Error{Kind: ErrInvalidBody, DF: df, ExpectedBytes: expectedBody, ActualBytes: len(body), Offset: -1}
	}
	if len(dst) < frameLength {
		return nil, &Error{Kind: ErrFrameLength, DF: df, ExpectedBytes: frameLength, ActualBytes: len(dst), Offset: -1}
	}

	output := dst[:frameLength]
	copy(output, body)
	output[0] = (df << 3) | (output[0] & 0x07)
	remainder := CRC24(output[:expectedBody])
	output[expectedBody] = byte(remainder >> 16)
	output[expectedBody+1] = byte(remainder >> 8)
	output[expectedBody+2] = byte(remainder)
	return output, nil
}

func bodyLengthForDF(df uint8) (int, error) {
	if df > 31 {
		return 0, frameError(ErrInvalidDF, df, 0, 0)
	}
	return FrameBytesForDF(df) - CRCSize, nil
}

// MustEncodeFrame is a convenience wrapper for constants and tests. It panics
// only for programmer-supplied invalid arguments.
func MustEncodeFrame(df uint8, body []byte) []byte {
	frame, err := EncodeFrame(df, body)
	if err != nil {
		panic(err)
	}
	return frame
}
