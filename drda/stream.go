package drda

import (
	"errors"
	"io"
	"sync"
)

// Decoder reads length-delimited DSS frames from an arbitrary io.Reader.
// io.ReadFull makes the result independent of TCP read boundaries and chunk
// sizes. A Decoder is intended for one connection/stream and is not safe for
// concurrent Next calls.
type Decoder struct {
	r         io.Reader
	cfg       Config
	tracker   *ChainTracker
	offset    int
	nextIndex int
}

// NewDecoder creates a streaming DRDA decoder.
func NewDecoder(r io.Reader, options ...Option) *Decoder {
	cfg := configFromOptions(options)
	return &Decoder{
		r:       r,
		cfg:     cfg,
		tracker: NewChainTracker(cfg),
	}
}

// Next returns the next complete DSS frame. It returns io.EOF at a clean stream
// end. A partial header or frame is returned as *ProtocolError wrapping
// ErrTruncated; underlying reader errors are returned unchanged.
func (d *Decoder) Next() (*Frame, error) {
	if d == nil || d.r == nil {
		return nil, protocolError(CodeDSSLengthMismatch, 0, "decoder reader is nil")
	}

	header := make([]byte, HeaderSize)
	n, err := io.ReadFull(d.r, header)
	if err != nil {
		if errors.Is(err, io.EOF) {
			if n == 0 {
				if d.cfg.ValidateChaining {
					if chainErr := d.tracker.Finish(); chainErr != nil {
						return nil, chainErr
					}
				}
				return nil, io.EOF
			}
			return nil, wrapProtocolError(CodeDSSLengthTooShort, d.offset,
				"partial DSSHDR at stream end", ErrTruncated)
		}
		if errors.Is(err, io.ErrUnexpectedEOF) {
			return nil, wrapProtocolError(CodeDSSLengthTooShort, d.offset,
				"partial DSSHDR", ErrTruncated)
		}
		return nil, err
	}

	startOffset := d.offset
	d.offset += HeaderSize

	declaredLength := int(uint16(header[0])<<8 | uint16(header[1]))
	if declaredLength < MinDSSLength {
		return nil, protocolError(CodeDSSLengthTooShort, startOffset,
			"DSS LL must be at least six")
	}
	if declaredLength > d.cfg.MaxFrameLength {
		return nil, protocolError(CodeDSSLengthMismatch, startOffset,
			"DSS LL exceeds configured maximum")
	}

	bodyLength := declaredLength - HeaderSize
	body := make([]byte, bodyLength)
	if bodyLength > 0 {
		if _, err := io.ReadFull(d.r, body); err != nil {
			if errors.Is(err, io.EOF) || errors.Is(err, io.ErrUnexpectedEOF) {
				return nil, wrapProtocolError(CodeDSSLengthMismatch, startOffset,
					"partial DSS body at stream end", ErrTruncated)
			}
			return nil, err
		}
	}
	d.offset += bodyLength

	raw := make([]byte, declaredLength)
	copy(raw, header)
	copy(raw[HeaderSize:], body)

	frame, parseErr := parseFrame(raw, d.cfg)
	if frame != nil {
		frame.Index = d.nextIndex
		frame.Offset = startOffset
		d.nextIndex++
	}
	if parseErr != nil {
		return frame, parseErr
	}

	if d.cfg.ValidateChaining {
		if chainErr := d.tracker.Observe(frame); chainErr != nil {
			return frame, chainErr
		}
	}
	return frame, nil
}

// Decode reads until EOF and returns all frames. A protocol error stops the
// loop and returns frames decoded before the failure.
func Decode(r io.Reader, options ...Option) ([]*Frame, error) {
	decoder := NewDecoder(r, options...)
	frames := make([]*Frame, 0)
	for {
		frame, err := decoder.Next()
		if errors.Is(err, io.EOF) {
			return frames, nil
		}
		if frame != nil {
			frames = append(frames, frame)
		}
		if err != nil {
			return frames, err
		}
	}
}

// Encoder writes DSS frames to an io.Writer.
type Encoder struct {
	w io.Writer
}

// NewEncoder creates a streaming DSS encoder.
func NewEncoder(w io.Writer) *Encoder { return &Encoder{w: w} }

// Encode writes one frame.
func (e *Encoder) Encode(frame *Frame) error {
	if e == nil || e.w == nil {
		return protocolError(CodeDSSLengthMismatch, 0, "encoder writer is nil")
	}
	return WriteFrame(e.w, frame)
}

// EncodeAll writes all frames in order.
func (e *Encoder) EncodeAll(frames ...*Frame) error {
	for _, frame := range frames {
		if err := e.Encode(frame); err != nil {
			return err
		}
	}
	return nil
}

// StreamParser is a push-style incremental parser for callers that receive
// TCP bytes as arbitrary chunks rather than an io.Reader. Feed is safe for
// concurrent use; calls are serialized, while chunk ordering remains the
// caller's responsibility.
type StreamParser struct {
	mu        sync.Mutex
	cfg       Config
	pending   []byte
	tracker   *ChainTracker
	offset    int
	nextIndex int
}

// NewStreamParser creates a push-style parser.
func NewStreamParser(options ...Option) *StreamParser {
	cfg := configFromOptions(options)
	return &StreamParser{
		cfg:     cfg,
		tracker: NewChainTracker(cfg),
	}
}

// Feed appends chunk and returns every complete frame currently available.
// It continues after a per-frame DDM or chain error and returns the first
// encountered error while retaining later decoded frames in the result.
func (p *StreamParser) Feed(chunk []byte) ([]*Frame, error) {
	if p == nil {
		return nil, protocolError(CodeDSSLengthMismatch, 0, "nil stream parser")
	}
	p.mu.Lock()
	defer p.mu.Unlock()

	if len(chunk) != 0 {
		p.pending = append(p.pending, chunk...)
	}
	frames := make([]*Frame, 0)
	var firstErr error

	for len(p.pending) >= HeaderSize {
		declaredLength := int(uint16(p.pending[0])<<8 | uint16(p.pending[1]))
		if declaredLength < MinDSSLength {
			return frames, protocolError(CodeDSSLengthTooShort, p.offset,
				"DSS LL must be at least six")
		}
		if declaredLength > p.cfg.MaxFrameLength {
			return frames, protocolError(CodeDSSLengthMismatch, p.offset,
				"DSS LL exceeds configured maximum")
		}
		if len(p.pending) < declaredLength {
			break
		}

		raw := make([]byte, declaredLength)
		copy(raw, p.pending[:declaredLength])
		p.pending = append([]byte(nil), p.pending[declaredLength:]...)

		frameStart := p.offset
		p.offset += declaredLength
		frame, err := parseFrame(raw, p.cfg)
		if frame != nil {
			frame.Index = p.nextIndex
			frame.Offset = frameStart
			p.nextIndex++
			frames = append(frames, frame)
		}
		if err != nil && firstErr == nil {
			firstErr = err
		}
		if p.cfg.ValidateChaining && frame != nil {
			if chainErr := p.tracker.Observe(frame); chainErr != nil && firstErr == nil {
				firstErr = chainErr
			}
		}
	}

	return frames, firstErr
}

// Write implements io.Writer so a parser can be used with io.Copy.
func (p *StreamParser) Write(chunk []byte) (int, error) {
	if _, err := p.Feed(chunk); err != nil {
		return len(chunk), err
	}
	return len(chunk), nil
}

// Parse feeds a complete byte slice and finishes chain validation. It is a
// convenience wrapper around Feed followed by Finish for callers that already
// have a complete buffer.
func (p *StreamParser) Parse(data []byte) ([]*Frame, error) {
	frames, err := p.Feed(data)
	if err != nil {
		return frames, err
	}
	return frames, p.Finish()
}

// Finish checks that a chained stream ended at a valid boundary.
func (p *StreamParser) Finish() error {
	if p == nil {
		return protocolError(CodeDSSLengthMismatch, 0, "nil stream parser")
	}
	p.mu.Lock()
	defer p.mu.Unlock()
	return p.tracker.Finish()
}

// Reset discards buffered bytes and chain state.
func (p *StreamParser) Reset() {
	if p == nil {
		return
	}
	p.mu.Lock()
	defer p.mu.Unlock()
	p.pending = nil
	p.tracker.Reset()
	p.offset = 0
	p.nextIndex = 0
}

// Buffered returns the number of bytes waiting for a complete DSS frame.
func (p *StreamParser) Buffered() int {
	if p == nil {
		return 0
	}
	p.mu.Lock()
	defer p.mu.Unlock()
	return len(p.pending)
}

// Parser is the push-style incremental parser alias.
type Parser = StreamParser

// NewParser creates a push-style parser.
func NewParser(options ...Option) *Parser {
	return NewStreamParser(options...)
}

// Reader is the streaming io.Reader-based decoder alias.
type Reader = Decoder

// NewReader creates a streaming decoder.
func NewReader(r io.Reader, options ...Option) *Reader {
	return NewDecoder(r, options...)
}

// Writer is the streaming DSS encoder alias.
type Writer = Encoder

// NewWriter creates a streaming encoder.
func NewWriter(w io.Writer) *Writer {
	return NewEncoder(w)
}

// ParseDSS decodes one exact DSS image.
func ParseDSS(data []byte, options ...Option) (*Frame, error) {
	return ParseFrame(data, options...)
}

// DecodeDSS decodes all DSS frames from a stream.
func DecodeDSS(r io.Reader, options ...Option) ([]*Frame, error) {
	return Decode(r, options...)
}

// EncodeDSS returns the exact wire bytes for a frame.
func EncodeDSS(frame *Frame) ([]byte, error) {
	return EncodeFrame(frame)
}

// VerifyDSS verifies a complete DSS byte stream.
func VerifyDSS(data []byte, options ...Option) error {
	return VerifyBytes(data, options...)
}
