package bmp

import (
	"encoding/binary"
	"errors"
	"io"
	"strconv"
)

// Config controls per-connection streaming limits.
type Config struct {
	// MaxBufferBytes is the maximum accepted total BMP frame length and the
	// maximum assembly budget retained for one connection. The zero value is
	// not used by NewDecoder; use DefaultConfig or NewDecoder options.
	MaxBufferBytes int
}

// DefaultConfig returns the production-safe default configuration.
func DefaultConfig() Config {
	return Config{MaxBufferBytes: DefaultMaxBufferBytes}
}

// Option configures a Decoder.
type Option func(*Config)

// WithMaxBufferBytes sets the strict per-connection frame/assembly limit.
// Values below CommonHeaderSize leave the default in place.
func WithMaxBufferBytes(maxBytes int) Option {
	return func(config *Config) {
		if maxBytes >= CommonHeaderSize {
			config.MaxBufferBytes = maxBytes
		}
	}
}

// WithMaxFrameBytes is an alias for WithMaxBufferBytes.
func WithMaxFrameBytes(maxBytes int) Option {
	return WithMaxBufferBytes(maxBytes)
}

// WithMaxBufferSize is a naming alias for WithMaxBufferBytes.
func WithMaxBufferSize(maxBytes int) Option {
	return WithMaxBufferBytes(maxBytes)
}

// WithMaxFrameSize is a naming alias for WithMaxBufferBytes.
func WithMaxFrameSize(maxBytes int) Option {
	return WithMaxBufferBytes(maxBytes)
}

// Decoder reads a continuous BMP byte stream from one connection or reader.
//
// A Decoder is intended for one stream and is not safe for concurrent use.
// Multiple router connections should each create their own Decoder.
type Decoder struct {
	reader     io.Reader
	config     Config
	nextOffset int64
	header     [CommonHeaderSize]byte
}

// NewDecoder creates a streaming BMP decoder with default four MiB limit.
func NewDecoder(reader io.Reader, options ...Option) *Decoder {
	config := DefaultConfig()
	for _, option := range options {
		if option != nil {
			option(&config)
		}
	}
	if config.MaxBufferBytes < CommonHeaderSize {
		config.MaxBufferBytes = DefaultMaxBufferBytes
	}
	return &Decoder{reader: reader, config: config}
}

// Decode reads and decodes one BMP message from reader using the default
// limits. For a long-lived connection, create one Decoder and call Next.
func Decode(reader io.Reader, options ...Option) (*Message, error) {
	return NewDecoder(reader, options...).Next()
}

// MaxBufferBytes returns the configured strict frame/assembly limit.
func (d *Decoder) MaxBufferBytes() int {
	return d.config.MaxBufferBytes
}

// InputOffset returns the absolute stream offset immediately after the last
// fully accepted frame header-length boundary.
func (d *Decoder) InputOffset() int64 {
	return d.nextOffset
}

// Next decodes and returns the next complete BMP message. It returns io.EOF
// cleanly at the end of the stream. A *DecodeError means the stream violates
// BMP framing; the returned offset is independent of reader chunk boundaries.
func (d *Decoder) Next() (*Message, error) {
	frameOffset := d.nextOffset
	headerBytes, err := io.ReadFull(d.reader, d.header[:])
	if err != nil {
		if errors.Is(err, io.EOF) && headerBytes == 0 {
			return nil, io.EOF
		}
		if errors.Is(err, io.ErrUnexpectedEOF) {
			return nil, decodeError(ErrShortCommonHeader, frameOffset+int64(headerBytes), frameOffset,
				"short BMP common header: "+err.Error())
		}
		return nil, &readerError{offset: frameOffset, err: err}
	}

	version := d.header[0]
	declaredLength64 := int64(binary.BigEndian.Uint32(d.header[1:5]))
	messageType := MessageType(d.header[5])

	if version != Version {
		return nil, frameDecodeError(ErrInvalidVersion, frameOffset,
			"unsupported BMP version "+strconv.Itoa(int(version))+"; expected "+strconv.Itoa(int(Version)))
	}
	if declaredLength64 < CommonHeaderSize {
		return nil, decodeError(ErrInvalidMessageLength, frameOffset+1, frameOffset,
			"message length "+strconv.FormatInt(declaredLength64, 10)+" is smaller than common header")
	}
	if declaredLength64 > int64(d.config.MaxBufferBytes) {
		return nil, decodeError(ErrFrameTooLarge, frameOffset+1, frameOffset,
			"declared frame length "+strconv.FormatInt(declaredLength64, 10)+
				" exceeds configured maximum "+strconv.Itoa(d.config.MaxBufferBytes))
	}
	if !knownMessageType(messageType) {
		return nil, decodeError(ErrInvalidMessageType, frameOffset+5, frameOffset,
			"unknown BMP message type "+strconv.Itoa(int(messageType)))
	}

	frameLength := int(declaredLength64)
	frame := make([]byte, frameLength)
	copy(frame[:CommonHeaderSize], d.header[:])
	bodyBytes, err := io.ReadFull(d.reader, frame[CommonHeaderSize:])
	if err != nil {
		if errors.Is(err, io.EOF) || errors.Is(err, io.ErrUnexpectedEOF) {
			return nil, decodeError(ErrTruncatedFrame,
				frameOffset+CommonHeaderSize+int64(bodyBytes), frameOffset,
				"declared frame is truncated: need "+strconv.Itoa(frameLength-CommonHeaderSize)+
					" body bytes, got "+strconv.Itoa(bodyBytes))
		}
		return nil, &readerError{offset: frameOffset, err: err}
	}

	message, err := parseFrame(frame, frameOffset)
	if err != nil {
		return nil, err
	}
	d.nextOffset += int64(frameLength)
	return message, nil
}

// Decode is an alias for Next for callers that prefer the Decode name.
func (d *Decoder) Decode() (*Message, error) {
	return d.Next()
}

// DecodeReader drains a reader and returns all accepted messages. If a
// rejection occurs, messages accepted before it are returned together with
// the *DecodeError.
func DecodeReader(reader io.Reader, options ...Option) ([]*Message, error) {
	decoder := NewDecoder(reader, options...)
	messages := make([]*Message, 0, 16)
	for {
		message, err := decoder.Next()
		if errors.Is(err, io.EOF) {
			return messages, nil
		}
		if err != nil {
			return messages, err
		}
		messages = append(messages, message)
	}
}

// ChunkReader presents a sequence of byte slices as one io.Reader. It is
// primarily useful for deterministic fragmentation tests and push adapters.
type ChunkReader struct {
	chunks [][]byte
	chunk  int
	offset int
}

// NewChunkReader creates a reader over the supplied chunks without copying
// them. Empty chunks are skipped.
func NewChunkReader(chunks [][]byte) *ChunkReader {
	return &ChunkReader{chunks: chunks}
}

// Read implements io.Reader.
func (r *ChunkReader) Read(p []byte) (int, error) {
	if len(p) == 0 {
		return 0, nil
	}
	for r.chunk < len(r.chunks) {
		chunk := r.chunks[r.chunk]
		if r.offset >= len(chunk) {
			r.chunk++
			r.offset = 0
			continue
		}
		n := copy(p, chunk[r.offset:])
		r.offset += n
		if r.offset == len(chunk) {
			r.chunk++
			r.offset = 0
		}
		return n, nil
	}
	return 0, io.EOF
}

type readerError struct {
	offset int64
	err    error
}

func (e *readerError) Error() string {
	return "bmp: read failure at offset " + strconv.FormatInt(e.offset, 10) + ": " + e.err.Error()
}

func (e *readerError) Unwrap() error { return e.err }
