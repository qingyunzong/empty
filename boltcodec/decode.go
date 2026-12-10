package boltcodec

import (
	"encoding/binary"
	"hash/crc32"
	"io"
)

type Decoder struct {
	buf    []byte
	start  int
	max    int
	closed bool
	err    error
}

// NewDecoder creates a stateful stream decoder with bounded buffering.
func NewDecoder(opts ...Option) (*Decoder, error) {
	c, err := applyOptions(opts...)
	if err != nil {
		return nil, err
	}
	return &Decoder{max: c.maxFrameSize}, nil
}

// Write appends a TCP byte fragment. It never retains p after returning.
func (d *Decoder) Write(p []byte) (int, error) {
	if d.err != nil {
		return 0, d.err
	}
	if d.closed {
		return 0, ErrDecoderClosed
	}
	d.compact()
	if len(d.buf)+len(p) > d.max {
		return 0, ErrFrameTooLarge
	}
	if cap(d.buf)-len(d.buf) >= len(p) {
		d.buf = append(d.buf, p...)
		return len(p), nil
	}

	next := make([]byte, len(d.buf)+len(p))
	copy(next, d.buf)
	copy(next[len(d.buf):], p)
	d.buf = next
	return len(p), nil
}

// Next returns the next complete frame, or nil when more bytes are required.
// A malformed frame is terminal and later calls return the same error.
func (d *Decoder) Next() (*Frame, error) {
	if d.err != nil {
		return nil, d.err
	}
	d.compact()

	frame, consumed, err := parseFrame(d.buf, d.max)
	if err == errIncomplete {
		if !d.closed {
			return nil, nil
		}
		if len(d.buf) == 0 {
			d.err = io.EOF
		} else {
			d.err = io.ErrUnexpectedEOF
		}
		return nil, d.err
	}
	if err != nil {
		d.err = err
		return nil, err
	}

	d.start = consumed
	d.compact()
	return frame, nil
}

// Close marks the stream complete and causes buffered partial frames to error.
func (d *Decoder) Close() error {
	d.closed = true
	return nil
}

// Reset clears all state and allows reuse after a non-malformed stream end.
func (d *Decoder) Reset() {
	d.buf = d.buf[:0]
	d.start = 0
	d.closed = false
	d.err = nil
}

func (d *Decoder) compact() {
	if d.start == 0 {
		return
	}
	remaining := len(d.buf) - d.start
	if remaining == 0 {
		d.buf = d.buf[:0]
		d.start = 0
		return
	}
	next := make([]byte, remaining)
	copy(next, d.buf[d.start:])
	d.buf = next
	d.start = 0
}

type FrameReader struct {
	r   io.Reader
	d   *Decoder
	tmp []byte
}

// NewFrameReader wraps an io.Reader with a bounded Decoder.
func NewFrameReader(r io.Reader, opts ...Option) (*FrameReader, error) {
	d, err := NewDecoder(opts...)
	if err != nil {
		return nil, err
	}
	return &FrameReader{r: r, d: d, tmp: make([]byte, 4096)}, nil
}

// Next reads from the underlying reader as needed and returns a complete frame.
func (r *FrameReader) Next() (*Frame, error) {
	for {
		frame, err := r.d.Next()
		if frame != nil || err != nil {
			return frame, err
		}

		n, readErr := r.r.Read(r.tmp)
		if n > 0 {
			if _, err := r.d.Write(r.tmp[:n]); err != nil {
				return nil, err
			}
		}
		if readErr != nil {
			if readErr == io.EOF {
				_ = r.d.Close()
				return r.d.Next()
			}
			return nil, readErr
		}
	}
}

func parseFrame(b []byte, maxFrameSize int) (*Frame, int, error) {
	if len(b) < 2 {
		return nil, 0, errIncomplete
	}
	if b[0] != ProtocolCodeBolt || (b[1] != ProtocolV1 && b[1] != ProtocolV2) {
		return nil, 0, ErrInvalidProtocol
	}
	if len(b) < 3 {
		return nil, 0, errIncomplete
	}

	frame := &Frame{Version: b[1], Type: b[2]}
	if frame.Type != TypeRequest && frame.Type != TypeResponse {
		return nil, 0, ErrInvalidFrameType
	}

	headerLength, err := decodeHeader(frame, b)
	if err != nil {
		return nil, 0, err
	}

	classLength := 0
	headerLengthValue := 0
	contentLength64 := uint64(frame.contentLengthValue())
	if frame.IsRequest() {
		classLength = int(frame.classLengthValue())
		headerLengthValue = int(frame.requestHeaderLengthValue())
	} else {
		headerLengthValue = int(frame.responseHeaderLengthValue())
	}

	payloadLength := uint64(classLength) + uint64(headerLengthValue) + contentLength64
	crcLength := 0
	if frame.Version == ProtocolV2 && frame.ProtocolSwitch&CRC32SwitchFlag != 0 {
		crcLength = 4
		frame.HasCRC = true
	}
	totalLength := uint64(headerLength) + payloadLength + uint64(crcLength)
	if totalLength > uint64(maxFrameSize) {
		return nil, 0, ErrFrameTooLarge
	}
	if totalLength > uint64(^uint(0)>>1) {
		return nil, 0, ErrFrameTooLarge
	}
	contentLength := int(contentLength64)
	if len(b) < int(totalLength) {
		return nil, 0, errIncomplete
	}

	total := int(totalLength)
	if frame.HasCRC {
		frameBuffer := b[:total:total]
		crcOffset := len(frameBuffer) - 4
		frame.CRC32 = binary.BigEndian.Uint32(frameBuffer[crcOffset:])
		actual := crc32.ChecksumIEEE(frameBuffer[:crcOffset])
		if actual != frame.CRC32 {
			return nil, 0, ErrChecksum
		}
	}

	offset := headerLength
	if frame.IsRequest() {
		frame.ClassName = append([]byte(nil), b[offset:offset+classLength]...)
		offset += classLength
	}
	frame.Header = append([]byte(nil), b[offset:offset+headerLengthValue]...)
	offset += headerLengthValue
	frame.Content = append([]byte(nil), b[offset:offset+contentLength]...)

	return frame, total, nil
}

func decodeHeader(frame *Frame, b []byte) (int, error) {
	if frame.Version == ProtocolV1 {
		return decodeV1Header(frame, b)
	}
	return decodeV2Header(frame, b)
}

func decodeV1Header(frame *Frame, b []byte) (int, error) {
	headerLength := v1RequestHeaderLength
	if frame.IsResponse() {
		headerLength = v1ResponseHeaderLength
	}
	if len(b) < headerLength {
		return 0, errIncomplete
	}

	frame.CommandCode = uint16(b[3])
	frame.RequestID = binary.BigEndian.Uint32(b[4:8])
	if frame.IsRequest() {
		frame.Timeout = binary.BigEndian.Uint32(b[8:12])
		frame.setClassLength(binary.BigEndian.Uint16(b[12:14]))
		frame.setRequestHeaderLength(binary.BigEndian.Uint16(b[14:16]))
		frame.setContentLength(binary.BigEndian.Uint32(b[16:20]))
	} else {
		frame.ResponseStatus = binary.BigEndian.Uint16(b[8:10])
		frame.setResponseHeaderLength(binary.BigEndian.Uint16(b[10:12]))
		frame.setContentLength(binary.BigEndian.Uint32(b[12:16]))
	}
	return headerLength, nil
}

func decodeV2Header(frame *Frame, b []byte) (int, error) {
	headerLength := v2RequestHeaderLength
	if frame.IsResponse() {
		headerLength = v2ResponseHeaderLength
	}
	if len(b) < headerLength {
		return 0, errIncomplete
	}

	frame.CommandCode = binary.BigEndian.Uint16(b[3:5])
	frame.RequestID = binary.BigEndian.Uint32(b[5:9])
	if frame.IsRequest() {
		frame.ProtocolSwitch = b[9]
		frame.Timeout = binary.BigEndian.Uint32(b[10:14])
		frame.setClassLength(binary.BigEndian.Uint16(b[14:16]))
		frame.setRequestHeaderLength(binary.BigEndian.Uint16(b[16:18]))
		frame.setContentLength(binary.BigEndian.Uint32(b[18:22]))
	} else {
		frame.ResponseStatus = binary.BigEndian.Uint16(b[9:11])
		frame.ProtocolSwitch = b[11]
		frame.setResponseHeaderLength(binary.BigEndian.Uint16(b[12:14]))
		frame.setContentLength(binary.BigEndian.Uint32(b[14:18]))
	}
	return headerLength, nil
}
