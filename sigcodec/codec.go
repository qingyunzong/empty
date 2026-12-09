package sigcodec

import (
	"errors"
	"io"
)

// Option configures a Decoder.
type Option func(*Decoder)

// WithMaxMessageSize overrides DefaultMaxMessageSize. Values below one keep the
// default 4 MiB limit. The limit applies to one accumulated frame.
func WithMaxMessageSize(size int) Option {
	return func(d *Decoder) {
		if size > 0 {
			d.maxMessageSize = size
		}
	}
}

// WithProtocol forces one grammar instead of auto-detecting each frame. It is
// useful when a TCP connection is known to carry only MGCP or only Megaco.
func WithProtocol(protocol Protocol) Option {
	return func(d *Decoder) {
		if protocol == ProtocolMGCP || protocol == ProtocolMegaco {
			d.protocol = protocol
		}
	}
}

// Decoder incrementally decodes protocol frames from an io.Reader, typically a
// TCP connection or a byte-stream reassembly reader.
//
// A Decoder is intended for use by one goroutine. The stateless ParseFrame and
// EncodeFrame functions are safe for concurrent use. Multiple Decoder values
// may run concurrently on separate readers.
type Decoder struct {
	reader         io.Reader
	buf            []byte
	offset         int
	readScratch    []byte
	maxMessageSize int
	protocol       Protocol
	eof            bool
}

// NewDecoder creates a streaming decoder with the default 4 MiB frame limit.
func NewDecoder(reader io.Reader, options ...Option) *Decoder {
	d := &Decoder{
		reader:         reader,
		maxMessageSize: DefaultMaxMessageSize,
		protocol:       ProtocolAuto,
		readScratch:    make([]byte, ReadChunkSize),
	}
	for _, option := range options {
		option(d)
	}
	d.buf = make([]byte, 0, d.maxMessageSize)
	return d
}

// Next returns the next complete frame. It returns io.EOF after the stream
// ends and every buffered frame has been decoded. A semantic parse error does
// not prevent later frames: the invalid complete frame is consumed and the
// next call continues with the following byte stream.
func (d *Decoder) Next() (*Frame, error) {
	for {
		pending := d.buf[d.offset:]
		if len(pending) > 0 {
			if end, isDot := hasStandaloneDotLine(pending); isDot {
				d.offset += end
				continue
			}

			end, protocol, err := locateFrame(pending, d.protocol, d.maxMessageSize, d.eof)
			if err != nil {
				return nil, err
			}
			if end > 0 {
				raw := make([]byte, end)
				copy(raw, pending[:end])
				d.offset += end

				if protocol == ProtocolAuto {
					protocol = detectProtocol(raw)
				}
				frame, parseErr := parseFrame(raw, protocol)
				if parseErr != nil {
					return nil, parseErr
				}
				return frame, nil
			}
		}
		pendingLength := len(d.buf) - d.offset
		if pendingLength >= d.maxMessageSize {
			return nil, tooLargeError(d.protocol, pendingLength)
		}

		if d.eof {
			if pendingLength == 0 {
				return nil, io.EOF
			}
			return nil, decodeError(
				ErrTruncated, detectProtocol(d.buf[d.offset:]), 0, pendingLength,
				"stream ended before frame boundary",
			)
		}

		d.compact()
		readSize := len(d.readScratch)
		if room := d.maxMessageSize - len(d.buf); room < readSize {
			readSize = room
		}
		n, readErr := d.reader.Read(d.readScratch[:readSize])
		if n > 0 {
			d.buf = append(d.buf, d.readScratch[:n]...)
		}
		if readErr != nil {
			if errors.Is(readErr, io.EOF) {
				d.eof = true
			} else {
				return nil, readErr
			}
		}
	}
}

// Decode is an alias for Next for callers that prefer Decode.
func (d *Decoder) Decode() (*Frame, error) {
	return d.Next()
}

// Buffered returns the number of unconsumed bytes currently retained by the
// decoder. It is mainly useful for audit metrics and tests.
func (d *Decoder) Buffered() int {
	return len(d.buf) - d.offset
}

// compact moves unconsumed bytes to the front before another read. It is not
// performed after every frame, avoiding an O(buffer) copy for each small frame
// in a large sticky TCP read.
func (d *Decoder) compact() {
	if d.offset == 0 {
		return
	}
	remaining := len(d.buf) - d.offset
	copy(d.buf, d.buf[d.offset:])
	d.buf = d.buf[:remaining]
	d.offset = 0
}

// Encoder writes Frame values to an io.Writer. It is not safe for concurrent
// use on the same Writer; use EncodeFrame for stateless concurrent encoding.
type Encoder struct {
	writer io.Writer
}

// NewEncoder creates a frame encoder.
func NewEncoder(writer io.Writer) *Encoder {
	return &Encoder{writer: writer}
}

// WriteFrame encodes and writes one frame. A decoded Frame retains its exact
// Raw bytes and is forwarded byte-for-byte; a Frame built from fields is
// serialized using the protocol-specific canonical form.
func (e *Encoder) WriteFrame(frame *Frame) error {
	payload, err := EncodeFrame(frame)
	if err != nil {
		return err
	}
	_, err = e.writer.Write(payload)
	return err
}

// WriteRaw writes an already encoded protocol frame.
func (e *Encoder) WriteRaw(payload []byte) error {
	_, err := e.writer.Write(payload)
	return err
}

// ParseFrame decodes one complete message byte slice using auto-detection.
// The returned Frame.Raw is an independent copy.
func ParseFrame(data []byte) (*Frame, error) {
	return ParseFrameWithProtocol(data, ProtocolAuto)
}

// ParseFrameWithProtocol decodes one complete message using the supplied
// grammar. ProtocolAuto performs detection.
func ParseFrameWithProtocol(data []byte, protocol Protocol) (*Frame, error) {
	if len(data) == 0 {
		return nil, decodeError(ErrInvalidMessage, protocol, 0, 0, "empty message")
	}
	if len(data) > DefaultMaxMessageSize {
		return nil, tooLargeError(protocol, len(data))
	}
	raw := make([]byte, len(data))
	copy(raw, data)
	return parseFrame(raw, protocol)
}

func parseFrame(raw []byte, protocol Protocol) (*Frame, error) {
	if protocol == ProtocolAuto {
		protocol = detectProtocol(raw)
	}
	switch protocol {
	case ProtocolMGCP:
		return parseMGCP(raw)
	case ProtocolMegaco:
		return parseMegaco(raw)
	default:
		return nil, decodeError(ErrUnknownProtocol, protocol, 1, 0, "first line is not MGCP or Megaco")
	}
}

// EncodeFrame serializes a frame. Parsed frames with Raw are returned as their
// exact wire representation. Structurally constructed MGCP frames are encoded
// canonically. Megaco frames should carry Raw because the package's parser
// preserves the full nested text tree.
func EncodeFrame(frame *Frame) ([]byte, error) {
	if frame == nil {
		return nil, decodeError(ErrInvalidMessage, ProtocolAuto, 0, 0, "nil frame")
	}
	if len(frame.Raw) > 0 {
		payload := make([]byte, len(frame.Raw))
		copy(payload, frame.Raw)
		return payload, nil
	}
	switch frame.Protocol {
	case ProtocolMGCP:
		return encodeMGCP(frame)
	case ProtocolMegaco:
		return nil, decodeError(
			ErrInvalidMessage, ProtocolMegaco, 0, 0,
			"Megaco encoding requires Frame.Raw; use ParseFrame or preserve the wire text",
		)
	default:
		return nil, decodeError(ErrUnknownProtocol, frame.Protocol, 0, 0, "cannot encode frame")
	}
}
