package bgp

import (
	"bufio"
	"bytes"
	"errors"
	"io"
)

// StreamDecoder reads length-framed BGP messages from an io.Reader.  It uses
// a buffered reader and optional pooled frame buffers.  A returned Message
// references its frame; call Next again only after the previous message is
// no longer needed, or call Message.Release when pooled ownership is used.
type StreamDecoder struct {
	reader   *bufio.Reader
	pool     *BufferPool
	asnWidth int
}

// StreamOption configures a StreamDecoder.
type StreamOption func(*StreamDecoder)

// WithStreamBufferPool sets the frame buffer pool.
func WithStreamBufferPool(pool *BufferPool) StreamOption {
	return func(d *StreamDecoder) {
		if pool != nil {
			d.pool = pool
		}
	}
}

// WithStreamASNWidth forces the initial AS_PATH width.  The decoder updates
// it automatically after an OPEN containing the four-octet ASN capability.
func WithStreamASNWidth(width int) StreamOption {
	return func(d *StreamDecoder) {
		if width == 2 || width == 4 {
			d.asnWidth = width
		}
	}
}

// NewStreamDecoder creates a streaming BGP decoder.
func NewStreamDecoder(reader io.Reader, options ...StreamOption) *StreamDecoder {
	d := &StreamDecoder{
		reader: bufio.NewReaderSize(reader, MaxMessageSize),
		pool:   DefaultBufferPool,
	}
	for _, option := range options {
		if option != nil {
			option(d)
		}
	}
	return d
}

// SetASNWidth sets the AS_PATH decoding width used by subsequent Next calls.
func (d *StreamDecoder) SetASNWidth(width int) {
	if width == 2 || width == 4 {
		d.asnWidth = width
	}
}

// Next reads and decodes the next BGP message.  It returns io.EOF cleanly at
// the end of the byte stream.  Protocol errors are returned as *BGPError.
func (d *StreamDecoder) Next() (*Message, error) {
	var header [HeaderSize]byte
	read, err := io.ReadFull(d.reader, header[:])
	if err != nil {
		if errors.Is(err, io.EOF) && read == 0 {
			return nil, io.EOF
		}
		bgpErr := headerError(HeaderSubcodeBadMessageLength, "truncated BGP message header")
		bgpErr.Err = err
		return nil, bgpErr
	}
	if !bytes.Equal(header[:MarkerSize], bgpMarker[:]) {
		return nil, headerError(HeaderSubcodeConnectionNotSynchronized, "BGP marker mismatch")
	}
	length := int(uint16(header[16])<<8 | uint16(header[17]))
	if length < HeaderSize || length > MaxMessageSize {
		return nil, headerError(HeaderSubcodeBadMessageLength, "BGP message length outside 19..4096")
	}

	frame := d.pool.Get(length)
	copy(frame, header[:])
	if _, err := io.ReadFull(d.reader, frame[HeaderSize:]); err != nil {
		d.pool.Put(frame)
		bgpErr := headerError(HeaderSubcodeBadMessageLength, "truncated BGP message body")
		bgpErr.Err = err
		return nil, bgpErr
	}

	message, decodeErr := decodeMessage(frame, DecodeOptions{ASNWidth: d.asnWidth})
	if message != nil {
		message.pool = d.pool
		if message.Open != nil && message.Open.AS4Supported() {
			d.asnWidth = 4
		}
	} else {
		d.pool.Put(frame)
	}
	return message, decodeErr
}

// StreamEncoder writes BGP messages through a buffered writer.
type StreamEncoder struct {
	writer *bufio.Writer
}

// NewStreamEncoder creates a streaming BGP encoder.
func NewStreamEncoder(writer io.Writer) *StreamEncoder {
	return &StreamEncoder{writer: bufio.NewWriterSize(writer, MaxMessageSize)}
}

// WriteMessage encodes and buffers one message.  Call Flush to push buffered
// bytes to the underlying writer.
func (e *StreamEncoder) WriteMessage(message *Message) error {
	wire, err := message.AppendWire(nil)
	if err != nil {
		return err
	}
	_, err = e.writer.Write(wire)
	return err
}

// Flush flushes the underlying buffered writer.
func (e *StreamEncoder) Flush() error { return e.writer.Flush() }

// Close flushes the encoder.  It does not close the underlying writer.
func (e *StreamEncoder) Close() error { return e.Flush() }
