package ptpv2

import (
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"sync"
)

const defaultReaderChunkSize = 32 << 10

// StreamDecoder turns arbitrary chunk boundaries into an ordered sequence of
// complete PTPv2 messages. A single instance represents one ordered byte
// stream (normally one clock domain/session). Its methods are guarded by a
// mutex, but concurrent Feed calls do not define a stable chunk order; gate
// way code should serialize writes for one stream or create one decoder per
// clock domain/session. DecodeMessage is the stateless concurrency-safe
// one-shot entry point.
type StreamDecoder struct {
	mu         sync.Mutex
	cfg        config
	buf        []byte
	baseOffset int64
	failed     *ParseError
	finished   bool
}

// NewStreamDecoder creates a bounded streaming decoder.
func NewStreamDecoder(options ...Option) (*StreamDecoder, error) {
	cfg, err := applyOptions(options)
	if err != nil {
		return nil, err
	}
	return &StreamDecoder{cfg: cfg}, nil
}

// MustNewStreamDecoder creates a decoder or panics on invalid options.
func MustNewStreamDecoder(options ...Option) *StreamDecoder {
	decoder, err := NewStreamDecoder(options...)
	if err != nil {
		panic(err)
	}
	return decoder
}

// Feed appends one arbitrary chunk and returns all complete messages decoded
// from it. Chunk boundaries have no effect on output or error offsets. If a
// malformed frame is encountered, already decoded messages in the same drain
// are returned together with a *ParseError; the decoder remains in a failed
// state until Reset.
func (d *StreamDecoder) Feed(chunk []byte) ([]*Message, error) {
	d.mu.Lock()
	defer d.mu.Unlock()

	if d.failed != nil {
		return nil, d.failed
	}
	if d.finished {
		return nil, parseError(KindTruncated, d.baseOffset, ErrTruncated,
			"Feed called after Finish")
	}
	if len(chunk) == 0 {
		return nil, nil
	}

	required := len(d.buf) + len(chunk)
	if required > d.cfg.maxMemory {
		return nil, parseError(KindMemoryLimit, d.baseOffset, ErrMemoryLimit,
			fmt.Sprintf("pending bytes would be %d, limit=%d", required, d.cfg.maxMemory))
	}
	if cap(d.buf) < required {
		next := make([]byte, required)
		copy(next, d.buf)
		d.buf = next[:len(d.buf)]
	}
	d.buf = append(d.buf, chunk...)
	return d.drainLocked()
}

// Finish signals end-of-stream. Any retained non-empty prefix is a truncated
// final frame and produces KindTruncated.
func (d *StreamDecoder) Finish() ([]*Message, error) {
	d.mu.Lock()
	defer d.mu.Unlock()

	if d.failed != nil {
		return nil, d.failed
	}
	if d.finished {
		return nil, nil
	}
	d.finished = true

	messages, err := d.drainLocked()
	if err != nil {
		d.failed = err.(*ParseError)
		return messages, err
	}
	if len(d.buf) == 0 {
		return messages, nil
	}

	detail := fmt.Sprintf("%d unconsumed octet(s) at end of stream", len(d.buf))
	if len(d.buf) >= 4 {
		declared := int(binary.BigEndian.Uint16(d.buf[2:4]))
		detail = fmt.Sprintf("truncated final frame: declared length=%d, retained=%d", declared, len(d.buf))
	}
	parseErr := parseError(KindTruncated, d.baseOffset, ErrTruncated, detail)
	d.failed = parseErr
	return messages, parseErr
}

// Reset discards all retained state and clears a fatal parse error so the
// instance can process a new stream.
func (d *StreamDecoder) Reset() {
	d.mu.Lock()
	defer d.mu.Unlock()
	d.buf = nil
	d.baseOffset = 0
	d.failed = nil
	d.finished = false
}

// BufferedBytes returns the number of unconsumed stream octets retained.
func (d *StreamDecoder) BufferedBytes() int {
	d.mu.Lock()
	defer d.mu.Unlock()
	return len(d.buf)
}

// BufferedCapacity returns the capacity of the retained internal buffer.
// It is exposed for memory-bound verification and remains within the
// configured MaxMemory limit.
func (d *StreamDecoder) BufferedCapacity() int {
	d.mu.Lock()
	defer d.mu.Unlock()
	return cap(d.buf)
}

// StreamOffset returns the absolute offset of the first retained octet.
func (d *StreamDecoder) StreamOffset() int64 {
	d.mu.Lock()
	defer d.mu.Unlock()
	return d.baseOffset
}

func (d *StreamDecoder) drainLocked() ([]*Message, error) {
	var messages []*Message

	for len(d.buf) > 0 {
		if len(d.buf) >= 4 {
			declaredLength := int(binary.BigEndian.Uint16(d.buf[2:4]))
			if declaredLength < HeaderSize {
				parseErr := parseError(KindLengthConflict, d.baseOffset, ErrLengthConflict,
					fmt.Sprintf("messageLength=%d is smaller than common header size %d",
						declaredLength, HeaderSize))
				d.failed = parseErr
				return messages, parseErr
			}
			if declaredLength > d.cfg.maxFrameSize {
				parseErr := parseError(KindLengthConflict, d.baseOffset, ErrLengthConflict,
					fmt.Sprintf("messageLength=%d exceeds configured MaxFrameSize=%d",
						declaredLength, d.cfg.maxFrameSize))
				d.failed = parseErr
				return messages, parseErr
			}
			if len(d.buf) < HeaderSize {
				break
			}
			if len(d.buf) < declaredLength {
				break
			}

			frame := d.buf[:declaredLength]
			message, err := decodeFrame(frame, d.baseOffset, d.cfg)
			if err != nil {
				d.failed = err.(*ParseError)
				return messages, err
			}
			messages = append(messages, message)
			d.buf = d.buf[declaredLength:]
			d.baseOffset += int64(declaredLength)
			continue
		}
		break
	}
	d.compactBufferLocked()
	return messages, nil
}

func (d *StreamDecoder) compactBufferLocked() {
	// A large feed can grow the backing array far beyond the small incomplete
	// prefix left after draining complete frames. Copy that prefix into an
	// exact-size buffer so a long-lived decoder does not retain oversized memory.
	if cap(d.buf) <= len(d.buf)*4+4096 {
		return
	}
	compacted := make([]byte, len(d.buf))
	copy(compacted, d.buf)
	d.buf = compacted
}

// Reader adapts an io.Reader to sequential Message values while using a
// bounded internal read scratch and StreamDecoder buffering.
type Reader struct {
	reader   io.Reader
	decoder  *StreamDecoder
	scratch  []byte
	pending  []*Message
	terminal error
	eof      bool
}

// NewReader creates a streaming frame reader.
func NewReader(reader io.Reader, options ...Option) (*Reader, error) {
	decoder, err := NewStreamDecoder(options...)
	if err != nil {
		return nil, err
	}
	return &Reader{
		reader:  reader,
		decoder: decoder,
		scratch: make([]byte, defaultReaderChunkSize),
	}, nil
}

// Next returns the next decoded message, or io.EOF after a clean stream end.
// A non-EOF error is a stable *ParseError or the underlying reader error.
func (r *Reader) Next() (*Message, error) {
	for {
		if len(r.pending) > 0 {
			message := r.pending[0]
			r.pending = r.pending[1:]
			return message, nil
		}
		if r.terminal != nil {
			err := r.terminal
			r.terminal = nil
			return nil, err
		}
		if r.eof {
			return nil, io.EOF
		}

		readCount, readErr := r.reader.Read(r.scratch)
		if readCount > 0 {
			messages, feedErr := r.decoder.Feed(r.scratch[:readCount])
			r.pending = append(r.pending, messages...)
			if feedErr != nil && r.terminal == nil {
				r.terminal = feedErr
			}
		}

		if readErr != nil {
			if errors.Is(readErr, io.EOF) {
				r.eof = true
				messages, finishErr := r.decoder.Finish()
				r.pending = append(r.pending, messages...)
				if finishErr != nil && r.terminal == nil {
					r.terminal = finishErr
				}
			} else if r.terminal == nil {
				r.terminal = readErr
			}
		}
	}
}

// DecodeStream reads all frames from reader and returns them in order.
// Parse errors return any messages decoded before the failure plus the error.
func DecodeStream(reader io.Reader, options ...Option) ([]*Message, error) {
	frameReader, err := NewReader(reader, options...)
	if err != nil {
		return nil, err
	}
	var messages []*Message
	for {
		message, nextErr := frameReader.Next()
		if errors.Is(nextErr, io.EOF) {
			return messages, nil
		}
		if nextErr != nil {
			return messages, nextErr
		}
		messages = append(messages, message)
	}
}

// Encoder writes encoded PTPv2 frames to an io.Writer.
type Encoder struct {
	writer io.Writer
}

// NewEncoder creates a stream encoder.
func NewEncoder(writer io.Writer) *Encoder {
	return &Encoder{writer: writer}
}

// WriteMessage encodes and writes one complete frame.
func (e *Encoder) WriteMessage(message *Message) error {
	frame, err := EncodeMessage(message)
	if err != nil {
		return err
	}
	_, err = e.writer.Write(frame)
	return err
}
