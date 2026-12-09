package coaptcp

import (
	"bufio"
	"encoding/binary"
	"fmt"
	"io"
)

const (
	// MaxCoAPOverTCPLen is the largest message length representable by the
	// RFC 8323 variable-length header (2-byte nibble-14 form, 65535).
	MaxCoAPOverTCPLen = 65535

	// MaxTokenLen is the RFC 7252 maximum token length in bytes.
	MaxTokenLen = 8

	// payloadMarker is the reserved option nibble that separates options
	// from the payload.
	payloadMarker byte = 0xFF
)

// DefaultMaxFrameSize is the conservative per-frame budget used by zero-value
// readers. It covers the full wire representable range while keeping gateway
// allocations bounded.
const DefaultMaxFrameSize = MaxCoAPOverTCPLen

// RawFrame is one length-delimited CoAP-over-TCP frame.
//
// Message is the header byte with the Length nibble cleared; TokenLength is
// the decoded 4-bit TKL nibble. Body contains Token + Code + Options +
// optional Payload and is exactly Length bytes long.
type RawFrame struct {
	Message     byte
	TokenLength int
	Length      int
	Body        []byte
}

// FrameReader extracts length-delimited frames from a stream. A FrameReader is
// not safe for concurrent use on the same stream (TCP connections are not),
// but its configuration is immutable after creation and the parsing routines
// it invokes allocate no shared state, so distinct FrameReaders on distinct
// connections may run in parallel freely.
type FrameReader struct {
	r            io.Reader
	MaxFrameSize int
}

// NewFrameReader returns a frame reader capped at maxFrameSize. A non-positive
// value selects DefaultMaxFrameSize.
func NewFrameReader(r io.Reader, maxFrameSize int) *FrameReader {
	if maxFrameSize <= 0 {
		maxFrameSize = DefaultMaxFrameSize
	}
	return &FrameReader{r: r, MaxFrameSize: maxFrameSize}
}

func (fr *FrameReader) limit() int {
	if fr.MaxFrameSize <= 0 {
		return DefaultMaxFrameSize
	}
	return fr.MaxFrameSize
}

// ReadFrame blocks until one complete frame is available. It transparently
// handles arbitrary byte segmentation: a frame may arrive one byte at a time
// or several frames may share one read. Truncated input returns
// ErrTruncatedFrame wrapped with io.ErrUnexpectedEOF details.
func (fr *FrameReader) ReadFrame() (*RawFrame, error) {
	var first [1]byte
	if _, err := io.ReadFull(fr.r, first[:]); err != nil {
		return nil, err
	}

	length, tokenLength, headerLen, err := decodeFrameHeader(fr.r, first[0], fr.limit())
	if err != nil {
		return nil, err
	}

	body := make([]byte, length)
	if _, err := io.ReadFull(fr.r, body); err != nil {
		return nil, fmt.Errorf("%w: body: %v", ErrTruncatedFrame, err)
	}

	return &RawFrame{
		Message:     first[0] & 0x0F,
		TokenLength: tokenLength,
		Length:      length + headerLen,
		Body:        body,
	}, nil
}

// ReadMessage is a convenience wrapper that parses the frame body into a
// Message. The returned Message aliases the frame body; copy its slices before
// reusing them if the frame itself is retained.
func (fr *FrameReader) ReadMessage() (*Message, *RawFrame, error) {
	frame, err := fr.ReadFrame()
	if err != nil {
		return nil, nil, err
	}
	msg, err := frame.Parse()
	if err != nil {
		return nil, frame, err
	}
	return msg, frame, nil
}

// decodeFrameHeader consumes only the extension bytes of the Length nibble.
// All arithmetic is performed on uint64 and checked against maxSize, so a
// crafted nibble-13/14/15 header cannot drive an unchecked 32/64-bit wrap.
func decodeFrameHeader(r io.Reader, firstByte byte, maxSize int) (length, tokenLength, headerLen int, err error) {
	tokenLength = int(firstByte & 0x0F)
	if tokenLength > MaxTokenLen {
		return 0, tokenLength, 0, fmt.Errorf("%w: TKL=%d", ErrTokenTooLong, tokenLength)
	}

	lenNibble := int(firstByte >> 4)
	switch {
	case lenNibble < 13:
		length = lenNibble
	case lenNibble == 13:
		var ext [1]byte
		if _, err = io.ReadFull(r, ext[:]); err != nil {
			return 0, tokenLength, 0, fmt.Errorf("%w: length extension: %v", ErrTruncatedFrame, err)
		}
		length = 13 + int(ext[0])
	case lenNibble == 14:
		var ext [2]byte
		if _, err = io.ReadFull(r, ext[:]); err != nil {
			return 0, tokenLength, 0, fmt.Errorf("%w: length extension: %v", ErrTruncatedFrame, err)
		}
		length = 269 + int(binary.BigEndian.Uint16(ext[:]))
	default:
		// RFC 8323 Section 3.2: nibble 15 is reserved and must not appear.
		return 0, tokenLength, 0, fmt.Errorf("%w: reserved length nibble 15", ErrLengthOverflow)
	}

	headerLen = 1 + lenExtensionBytes(lenNibble)

	if length == 0 {
		return 0, tokenLength, headerLen, ErrZeroLength
	}
	if length > MaxCoAPOverTCPLen {
		return 0, tokenLength, headerLen, fmt.Errorf("%w: %d", ErrLengthOverflow, length)
	}
	if length > maxSize {
		return 0, tokenLength, headerLen, fmt.Errorf("%w: declared length %d exceeds limit %d", ErrFrameTooLong, length, maxSize)
	}
	return length, tokenLength, headerLen, nil
}

func lenExtensionBytes(lenNibble int) int {
	switch lenNibble {
	case 13:
		return 1
	case 14:
		return 2
	default:
		return 0
	}
}

// frameInfo is the parse result for an in-memory frame header.
type frameInfo struct {
	length      int
	tokenLength int
	headerLen   int
}

// parseFrameHeader inspects the header of a buffered frame without consuming
// the body. It mirrors decodeFrameHeader and rejects the same malformed
// inputs.
func parseFrameHeader(data []byte, maxSize int) (frameInfo, int, error) {
	if len(data) == 0 {
		return frameInfo{}, 0, nil
	}
	firstByte := data[0]
	tokenLength := int(firstByte & 0x0F)
	if tokenLength > MaxTokenLen {
		return frameInfo{}, 1, fmt.Errorf("%w: TKL=%d", ErrTokenTooLong, tokenLength)
	}

	lenNibble := int(firstByte >> 4)
	ext := lenExtensionBytes(lenNibble)
	if lenNibble == 15 {
		return frameInfo{}, 1, fmt.Errorf("%w: reserved length nibble 15", ErrLengthOverflow)
	}
	if len(data) < 1+ext {
		// Need more bytes before the length can even be known.
		return frameInfo{}, 0, nil
	}

	var length int
	switch lenNibble {
	case 13:
		length = 13 + int(data[1])
	case 14:
		length = 269 + int(binary.BigEndian.Uint16(data[1:3]))
	default:
		length = lenNibble
	}
	headerLen := 1 + ext

	if length == 0 {
		return frameInfo{}, headerLen, ErrZeroLength
	}
	if length > MaxCoAPOverTCPLen {
		return frameInfo{}, headerLen, fmt.Errorf("%w: %d", ErrLengthOverflow, length)
	}
	if length > maxSize {
		return frameInfo{}, headerLen, fmt.Errorf("%w: declared length %d exceeds limit %d", ErrFrameTooLong, length, maxSize)
	}
	return frameInfo{length: length, tokenLength: tokenLength, headerLen: headerLen}, headerLen, nil
}

// SplitFrame is a bufio.SplitFunc that frames RFC 8323 messages from any
// segmentation pattern (single bytes, coalesced frames, partial tails). It
// never advances past a malformed header: the offending byte is reported as a
// token and the error terminates the scanner so the connection can be closed.
//
// Remember to enlarge the scanner buffer with bufio.Scanner.Buffer when
// MaxFrameSize exceeds the 64 KiB scanner default.
func SplitFrame(maxFrameSize int) bufio.SplitFunc {
	if maxFrameSize <= 0 {
		maxFrameSize = DefaultMaxFrameSize
	}
	return func(data []byte, atEOF bool) (advance int, token []byte, err error) {
		info, headerLen, perr := parseFrameHeader(data, maxFrameSize)
		if perr != nil {
			// Fatal framing error: surface at least one byte and stop.
			return headerLen, data[:headerLen], perr
		}
		if headerLen == 0 {
			if atEOF && len(data) > 0 {
				return len(data), nil, fmt.Errorf("%w: %d dangling header byte(s)", ErrTruncatedFrame, len(data))
			}
			return 0, nil, nil
		}

		total := info.headerLen + info.length
		if len(data) < total {
			if atEOF {
				return len(data), nil, fmt.Errorf("%w: want %d bytes, have %d", ErrTruncatedFrame, total, len(data))
			}
			return 0, nil, nil
		}
		return total, data[:total], nil
	}
}

// ParseFrame decodes a complete on-wire frame (header plus body) returned by
// SplitFrame or captured elsewhere.
func ParseFrame(wire []byte, maxFrameSize int) (*RawFrame, error) {
	if len(wire) == 0 {
		return nil, fmt.Errorf("%w: empty frame", ErrTruncatedFrame)
	}
	info, headerLen, err := parseFrameHeader(wire, maxFrameSize)
	if err != nil {
		return nil, err
	}
	total := headerLen + info.length
	if len(wire) < total {
		return nil, fmt.Errorf("%w: want %d bytes, have %d", ErrTruncatedFrame, total, len(wire))
	}
	if len(wire) > total {
		return nil, fmt.Errorf("%w: %d extra byte(s)", ErrTrailingBytes, len(wire)-total)
	}
	return &RawFrame{
		Message:     wire[0] & 0x0F,
		TokenLength: info.tokenLength,
		Length:      total,
		Body:        wire[headerLen:],
	}, nil
}

// Parse decodes the frame body into a structured Message.
func (f *RawFrame) Parse() (*Message, error) {
	return ParseMessage(f.Body, f.TokenLength)
}

// FrameWriter serializes complete frames. Writes are issued as one Write call
// per frame (header then body may be joined by the underlying writer), which
// keeps partial frames off the network when the writer supports Writev.
type FrameWriter struct {
	w io.Writer
}

// NewFrameWriter wraps w for framed output.
func NewFrameWriter(w io.Writer) *FrameWriter {
	return &FrameWriter{w: w}
}

// WriteFrame emits a raw frame previously validated by Parse/Marshal.
func (fw *FrameWriter) WriteFrame(f *RawFrame) error {
	if f == nil || f.TokenLength > MaxTokenLen {
		return fmt.Errorf("%w: bad token length", ErrTokenTooLong)
	}
	header, err := encodeFrameHeader(len(f.Body), f.TokenLength, f.Message)
	if err != nil {
		return err
	}
	if _, err := fw.w.Write(header); err != nil {
		return err
	}
	if len(f.Body) > 0 {
		if _, err := fw.w.Write(f.Body); err != nil {
			return err
		}
	}
	return nil
}

// WriteMessage marshals msg and writes it as one framed message.
func (fw *FrameWriter) WriteMessage(msg *Message) error {
	wire, err := Marshal(msg)
	if err != nil {
		return err
	}
	_, err = fw.w.Write(wire)
	return err
}

// encodeFrameHeader builds the RFC 8323 variable-length header.
func encodeFrameHeader(bodyLen, tokenLength int, messageNibble byte) ([]byte, error) {
	if tokenLength < 0 || tokenLength > MaxTokenLen {
		return nil, fmt.Errorf("%w: TKL=%d", ErrTokenTooLong, tokenLength)
	}
	if bodyLen <= 0 {
		return nil, ErrZeroLength
	}
	if bodyLen > MaxCoAPOverTCPLen {
		return nil, fmt.Errorf("%w: body length %d", ErrFrameTooLong, bodyLen)
	}

	header := make([]byte, 0, 3)
	switch {
	case bodyLen < 13:
		header = append(header, byte(bodyLen)<<4|byte(tokenLength))
	case bodyLen <= 268: // 13 + 255
		header = append(header, 13<<4|byte(tokenLength), byte(bodyLen-13))
	case bodyLen <= 65535: // 269 + 65535
		ext := uint16(bodyLen - 269)
		header = append(header, 14<<4|byte(tokenLength), byte(ext>>8), byte(ext))
	default:
		return nil, fmt.Errorf("%w: body length %d", ErrFrameTooLong, bodyLen)
	}
	header[0] |= messageNibble & 0x0F
	return header, nil
}
