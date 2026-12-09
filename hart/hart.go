// Package hart encodes and decodes HART frames from serial byte streams.
//
// Decoder is a single-writer state machine. Give each goroutine its own
// Decoder; the package has no mutable global state and needs no locks. Frames
// delivered to a FrameHandler reference the decoder's internal buffer and are
// only valid during that callback. Call Frame.Clone before retaining a frame.
package hart

import (
	"errors"
)

const (
	// MinPreamble and MaxPreamble are the accepted HART 0xFF preamble bounds.
	MinPreamble = 2
	MaxPreamble = 20

	// DefaultPreamble is used by Encode when Frame.Preamble is zero.
	DefaultPreamble = 5

	// MaxPayloadLength is the largest value representable by the byte-count field.
	MaxPayloadLength = 255

	// MaxFrameSize is the largest frame without its preamble.
	MaxFrameSize = 1 + 5 + 1 + 1 + MaxPayloadLength + 1

	// MaxEncodedSize is the largest wire representation accepted by Encoder.
	MaxEncodedSize = MaxPreamble + MaxFrameSize
)

// Delimiter identifies HART frame direction and address form.
type Delimiter byte

const (
	ShortRequest  Delimiter = 0x02
	LongRequest   Delimiter = 0x06
	ShortResponse Delimiter = 0x01
	LongResponse  Delimiter = 0x05
)

var (
	ErrEmptyFrame       = errors.New("hart: empty frame")
	ErrInvalidPreamble  = errors.New("hart: invalid preamble")
	ErrInvalidDelimiter = errors.New("hart: invalid delimiter")
	ErrInvalidAddress   = errors.New("hart: invalid address length")
	ErrInvalidByteCount = errors.New("hart: response byte count must include response code and status")
	ErrInvalidChecksum  = errors.New("hart: invalid longitudinal parity checksum")
	ErrTruncatedFrame   = errors.New("hart: truncated frame")
	ErrTrailingBytes    = errors.New("hart: trailing bytes after frame")
	ErrFrameTooLarge    = errors.New("hart: frame too large")
)

// Frame is a decoded HART frame or a frame to encode.
type Frame struct {
	Preamble  int
	Delimiter Delimiter
	Address   []byte
	Command   byte
	Data      []byte
	Checksum  byte
}

// Valid reports whether d is one of the four HART delimiters.
func (d Delimiter) Valid() bool {
	switch d {
	case ShortRequest, LongRequest, ShortResponse, LongResponse:
		return true
	default:
		return false
	}
}

// IsLong reports whether the frame uses the five-byte extended address.
func (d Delimiter) IsLong() bool {
	return d == LongRequest || d == LongResponse
}

// IsResponse reports whether the delimiter identifies a slave response.
func (d Delimiter) IsResponse() bool {
	return d == ShortResponse || d == LongResponse
}

// AddressSize returns one for a short address and five for a long address.
func (d Delimiter) AddressSize() int {
	if d.IsLong() {
		return 5
	}
	return 1
}

// IsLong reports whether the frame uses the five-byte extended address.
func (f Frame) IsLong() bool {
	return f.Delimiter.IsLong()
}

// IsResponse reports whether the frame is a slave response.
func (f Frame) IsResponse() bool {
	return f.Delimiter.IsResponse()
}

// Clone returns a frame with independent address and data backing arrays.
func (f Frame) Clone() Frame {
	clone := f
	if f.Address != nil {
		clone.Address = append([]byte(nil), f.Address...)
	}
	if f.Data != nil {
		clone.Data = append([]byte(nil), f.Data...)
	}
	return clone
}

// ComputeChecksum returns the XOR of every frame byte from the delimiter
// through the final payload byte. Preamble bytes are not included.
func (f Frame) ComputeChecksum() byte {
	var checksum byte
	checksum ^= byte(f.Delimiter)
	for _, b := range f.Address {
		checksum ^= b
	}
	checksum ^= f.Command
	checksum ^= byte(len(f.Data))
	for _, b := range f.Data {
		checksum ^= b
	}
	return checksum
}

// Size returns the complete wire size, including the preamble and checksum.
func (f Frame) Size() (int, error) {
	if err := f.validate(); err != nil {
		return 0, err
	}
	preamble := f.Preamble
	if preamble == 0 {
		preamble = DefaultPreamble
	}
	size := preamble + 1 + len(f.Address) + 1 + 1 + len(f.Data) + 1
	if size > MaxEncodedSize {
		return 0, ErrFrameTooLarge
	}
	return size, nil
}

// MarshalBinary returns the complete HART wire representation.
func (f Frame) MarshalBinary() ([]byte, error) {
	size, err := f.Size()
	if err != nil {
		return nil, err
	}
	wire := make([]byte, 0, size)
	return f.appendBinary(wire)
}

// Encode is an idiomatic alias for MarshalBinary.
func (f Frame) Encode() ([]byte, error) {
	return f.MarshalBinary()
}

// MarshalBinaryTo appends the complete HART frame to dst.
func (f Frame) MarshalBinaryTo(dst []byte) ([]byte, error) {
	if _, err := f.Size(); err != nil {
		return dst, err
	}
	return f.appendBinary(dst)
}

func (f Frame) appendBinary(dst []byte) ([]byte, error) {
	preamble := f.Preamble
	if preamble == 0 {
		preamble = DefaultPreamble
	}
	for i := 0; i < preamble; i++ {
		dst = append(dst, 0xFF)
	}

	start := len(dst)
	dst = append(dst, byte(f.Delimiter))
	dst = append(dst, f.Address...)
	dst = append(dst, f.Command)
	dst = append(dst, byte(len(f.Data)))
	dst = append(dst, f.Data...)

	var checksum byte
	for _, b := range dst[start:] {
		checksum ^= b
	}
	return append(dst, checksum), nil
}

func (f Frame) validate() error {
	if !f.Delimiter.Valid() {
		return ErrInvalidDelimiter
	}
	if f.Preamble != 0 && (f.Preamble < MinPreamble || f.Preamble > MaxPreamble) {
		return ErrInvalidPreamble
	}
	if len(f.Address) != f.Delimiter.AddressSize() {
		return ErrInvalidAddress
	}
	if len(f.Data) > MaxPayloadLength {
		return ErrFrameTooLarge
	}
	if f.Delimiter.IsResponse() && len(f.Data) < 2 {
		return ErrInvalidByteCount
	}
	return nil
}

// ParseFrame parses one complete frame. Returned Address and Data slices alias
// p. Use Frame.Clone if the input buffer will be reused.
func ParseFrame(p []byte) (Frame, error) {
	if len(p) == 0 {
		return Frame{}, ErrEmptyFrame
	}

	preamble := 0
	for preamble < len(p) && p[preamble] == 0xFF {
		preamble++
	}
	if preamble < MinPreamble || preamble > MaxPreamble || preamble == len(p) {
		return Frame{}, ErrInvalidPreamble
	}

	delimiter := Delimiter(p[preamble])
	if !delimiter.Valid() {
		return Frame{}, ErrInvalidDelimiter
	}

	addressSize := delimiter.AddressSize()
	commandAt := preamble + 1 + addressSize
	byteCountAt := commandAt + 1
	if len(p) <= byteCountAt {
		return Frame{}, ErrTruncatedFrame
	}

	byteCount := int(p[byteCountAt])
	if delimiter.IsResponse() && byteCount < 2 {
		return Frame{}, ErrInvalidByteCount
	}

	dataStart := byteCountAt + 1
	checksumAt := dataStart + byteCount
	if checksumAt >= len(p) {
		return Frame{}, ErrTruncatedFrame
	}
	if checksumAt+1 != len(p) {
		return Frame{}, ErrTrailingBytes
	}

	var checksum byte
	for _, b := range p[preamble:checksumAt] {
		checksum ^= b
	}
	if checksum != p[checksumAt] {
		return Frame{}, ErrInvalidChecksum
	}

	return Frame{
		Preamble:  preamble,
		Delimiter: delimiter,
		Address:   p[preamble+1 : commandAt],
		Command:   p[commandAt],
		Data:      p[dataStart:checksumAt],
		Checksum:  p[checksumAt],
	}, nil
}

// FrameHandler receives a successfully decoded frame.
type FrameHandler func(Frame)

// ErrorHandler receives a resynchronization error. The decoder has already
// discarded the malformed candidate and is searching for the next preamble.
type ErrorHandler func(error)

type decoderState uint8

const (
	statePreamble decoderState = iota
	stateAddress
	stateCommand
	stateByteCount
	stateData
	stateChecksum
)

// Decoder incrementally parses HART frames from arbitrary byte-slice boundaries.
type Decoder struct {
	onFrame FrameHandler
	onError ErrorHandler

	state     decoderState
	preamble  int
	length    int
	address   int
	byteCount int
	dataEnd   int
	checksum  byte

	delimiter Delimiter
	buffer    [MaxFrameSize]byte
	frame     Frame
}

// NewDecoder creates a streaming decoder. A nil error handler discards errors.
func NewDecoder(onFrame FrameHandler, onError ErrorHandler) *Decoder {
	return &Decoder{
		onFrame: onFrame,
		onError: onError,
	}
}

// Reset discards all buffered half-frame state.
func (d *Decoder) Reset() {
	d.state = statePreamble
	d.preamble = 0
	d.length = 0
	d.address = 0
	d.byteCount = 0
	d.dataEnd = 0
	d.checksum = 0
	d.delimiter = 0
	d.frame = Frame{}
}

// Write feeds bytes into the decoder and always consumes the complete slice.
// Malformed candidates are reported through the ErrorHandler, not as Write's
// result, so serial reads can continue after resynchronization.
func (d *Decoder) Write(p []byte) (int, error) {
	for i := range p {
		d.DecodeByte(p[i])
	}
	return len(p), nil
}

// DecodeByte feeds one serial byte. The boolean result is true exactly when a
// complete frame is delivered to the FrameHandler.
func (d *Decoder) DecodeByte(b byte) (bool, error) {
	switch d.state {
	case statePreamble:
		return d.decodePreamble(b)
	case stateAddress:
		d.buffer[d.length] = b
		d.checksum ^= b
		d.length++
		if d.length == 1+d.address {
			d.state = stateCommand
		}
	case stateCommand:
		d.buffer[d.length] = b
		d.checksum ^= b
		d.length++
		d.frame.Command = b
		d.state = stateByteCount
	case stateByteCount:
		return d.decodeByteCount(b)
	case stateData:
		d.buffer[d.length] = b
		d.checksum ^= b
		d.length++
		if d.length == d.dataEnd {
			d.state = stateChecksum
		}
	case stateChecksum:
		return d.decodeChecksum(b)
	}
	return false, nil
}

func (d *Decoder) decodePreamble(b byte) (bool, error) {
	if b == 0xFF {
		d.preamble++
		return false, nil
	}

	if d.preamble < MinPreamble || d.preamble > MaxPreamble {
		d.restart()
		return false, nil
	}

	delimiter := Delimiter(b)
	if !delimiter.Valid() {
		return d.fail(ErrInvalidDelimiter)
	}

	d.delimiter = delimiter
	d.address = delimiter.AddressSize()
	d.buffer[0] = b
	d.length = 1
	d.checksum = b
	d.state = stateAddress
	return false, nil
}

func (d *Decoder) decodeByteCount(b byte) (bool, error) {
	d.buffer[d.length] = b
	d.checksum ^= b
	d.length++
	d.byteCount = int(b)

	if d.delimiter.IsResponse() && d.byteCount < 2 {
		return d.fail(ErrInvalidByteCount)
	}

	d.dataEnd = d.length + d.byteCount
	if d.dataEnd+1 > len(d.buffer) {
		return d.fail(ErrFrameTooLarge)
	}
	if d.byteCount == 0 {
		d.state = stateChecksum
	} else {
		d.state = stateData
	}
	return false, nil
}

func (d *Decoder) decodeChecksum(b byte) (bool, error) {
	d.buffer[d.length] = b
	d.length++

	if d.checksum != b {
		return d.fail(ErrInvalidChecksum)
	}

	byteCountAt := 1 + d.address + 1
	dataStart := byteCountAt + 1
	d.frame.Preamble = d.preamble
	d.frame.Delimiter = d.delimiter
	d.frame.Address = d.buffer[1 : 1+d.address]
	d.frame.Data = d.buffer[dataStart:d.dataEnd]
	d.frame.Checksum = b

	frame := d.frame
	if d.onFrame != nil {
		d.onFrame(frame)
	}
	d.Reset()
	return true, nil
}

func (d *Decoder) fail(err error) (bool, error) {
	d.Reset()
	if d.onError != nil {
		d.onError(err)
	}
	return false, err
}

func (d *Decoder) restart() {
	d.state = statePreamble
	d.preamble = 0
	d.length = 0
	d.address = 0
	d.byteCount = 0
	d.dataEnd = 0
	d.checksum = 0
	d.delimiter = 0
}
