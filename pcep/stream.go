package pcep

import (
	"io"
)

// Reader reads length-delimited PCEP frames from a TCP-like byte stream.
// It performs io.ReadFull so arbitrary chunk boundaries and one-byte reads
// cannot cause short reads or indexing panics. A Reader is intended for one
// connection and must not be used concurrently.
type Reader struct {
	source io.Reader
	header [HeaderSize]byte
}

// NewReader wraps a stream reader.
func NewReader(source io.Reader) *Reader {
	return &Reader{source: source}
}

// ReadMessage reads and strictly decodes one PCEP message. At clean EOF with
// no header bytes, it returns io.EOF unchanged. A partial header or body is
// reported as a pcep.Error wrapping io.ErrUnexpectedEOF.
func (r *Reader) ReadMessage() (*Message, error) {
	if _, err := io.ReadFull(r.source, r.header[:]); err != nil {
		return nil, err
	}

	header, err := ParseHeader(r.header[:])
	if err != nil {
		return nil, err
	}

	frame := make([]byte, header.Length)
	copy(frame[:HeaderSize], r.header[:])
	if header.Length > HeaderSize {
		if _, err := io.ReadFull(r.source, frame[HeaderSize:]); err != nil {
			return nil, err
		}
	}

	message, _, err := DecodeMessage(frame)
	return message, err
}

// StreamDecoder accumulates arbitrary TCP chunks and emits complete frames.
// It is useful when a gateway already owns read buffers and wants a Feed API.
// A StreamDecoder is not safe for concurrent use; each TCP connection needs
// its own instance.
type StreamDecoder struct {
	pending []byte
}

// NewStreamDecoder creates an empty chunk accumulator.
func NewStreamDecoder() *StreamDecoder {
	return &StreamDecoder{}
}

// PendingBytes returns the number of buffered incomplete bytes.
func (d *StreamDecoder) PendingBytes() int {
	return len(d.pending)
}

// Feed appends chunk and decodes every complete PCEP frame currently present.
// Returned messages own their frame bytes; later Feed calls do not mutate
// them. On a protocol error, already decoded messages are returned with the
// error and the decoder should normally close the connection.
func (d *StreamDecoder) Feed(chunk []byte) ([]*Message, error) {
	d.pending = append(d.pending, chunk...)
	var messages []*Message
	offset := 0

	for len(d.pending)-offset >= HeaderSize {
		length := int(uint16(d.pending[offset+2])<<8 | uint16(d.pending[offset+3]))
		if length < HeaderSize {
			return messages, lengthError(
				CodeMessageLengthTooSmall, offset+2, "message-length",
				HeaderSize, length, "message length includes the four-byte common header")
		}
		if len(d.pending)-offset < length {
			break
		}

		frame := d.pending[offset : offset+length]
		message, err := Parse(frame)
		if err != nil {
			return messages, err
		}
		messages = append(messages, message)
		offset += length
	}

	if offset > 0 {
		tail := d.pending[offset:]
		if len(tail) > 0 {
			compacted := make([]byte, len(tail))
			copy(compacted, tail)
			d.pending = compacted
		} else {
			d.pending = nil
		}
	}
	return messages, nil
}

// Reset discards any partial frame.
func (d *StreamDecoder) Reset() {
	d.pending = nil
}
