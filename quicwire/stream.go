package quicwire

import (
	"io"
)

// StreamReader incrementally decodes QUIC frames from a byte stream whose
// individual frames may arrive split across multiple Read calls. It never
// scans beyond an advertised length and bounds its buffer with MaxFrameSize,
// so hostile length fields cannot force unbounded memory growth.
type StreamReader struct {
	r            io.Reader
	buf          []byte
	start        int // unconsumed bytes begin here
	maxFrameSize int64
}

// NewStreamReader wraps r with the default 64 KiB per-frame budget.
func NewStreamReader(r io.Reader) *StreamReader {
	return NewStreamReaderLimit(r, defaultMaxFrameSize)
}

// NewStreamReaderLimit wraps r with an explicit per-frame byte budget. A
// frame header advertising more bytes than limit yields ErrFrameTooLarge.
func NewStreamReaderLimit(r io.Reader, limit int64) *StreamReader {
	if limit <= 0 {
		limit = defaultMaxFrameSize
	}
	return &StreamReader{
		r:            r,
		buf:          make([]byte, 0, 128),
		maxFrameSize: limit,
	}
}

// Reset points the reader at a new underlying stream and drops all buffered
// state, allowing reuse without reallocating.
func (s *StreamReader) Reset(r io.Reader) {
	s.r = r
	s.buf = s.buf[:0]
	s.start = 0
}

// compact moves unconsumed bytes to the front of the buffer.
func (s *StreamReader) compact() {
	if s.start == 0 {
		return
	}
	n := copy(s.buf, s.buf[s.start:])
	s.buf = s.buf[:n]
	s.start = 0
}

// refill appends more bytes from the underlying reader. EOF with no new bytes
// returns io.EOF; EOF with partial data returns the bytes and leaves EOF for
// the next call.
func (s *StreamReader) refill() error {
	s.compact()
	if int64(cap(s.buf)) > s.maxFrameSize {
		// Keep the backing array within the configured budget.
		s.buf = append(make([]byte, 0, s.maxFrameSize), s.buf...)
	}
	if cap(s.buf) == len(s.buf) {
		grown := len(s.buf) * 2
		if grown == 0 {
			grown = 128
		}
		if int64(grown) > s.maxFrameSize {
			grown = int(s.maxFrameSize)
		}
		if grown <= len(s.buf) {
			return ErrFrameTooLarge
		}
		grownBuf := make([]byte, len(s.buf), grown)
		copy(grownBuf, s.buf)
		s.buf = grownBuf
	}
	n, err := s.r.Read(s.buf[len(s.buf):cap(s.buf)])
	s.buf = s.buf[:len(s.buf)+n]
	if err == io.EOF && n > 0 {
		return nil
	}
	return err
}

// ReadFrame returns the next decoded frame and its wire length. Data fields
// alias the reader's internal buffer and remain valid only until the next
// ReadFrame call; copy them if longer retention is needed.
//
// It returns io.EOF only when the stream ends exactly on a frame boundary;
// a frame cut short by EOF yields io.ErrUnexpectedEOF. Malformed frames
// return the package's typed errors.
func (s *StreamReader) ReadFrame() (Frame, int, error) {
	for {
		if s.start < len(s.buf) {
			f, n, err := parseFrame(s.buf[s.start:], false)
			if err == nil {
				if sf, ok := f.(*StreamFrame); ok && !sf.LenPresent {
					return s.consumeLenlessStream(sf, n)
				}
				s.start += n
				return f, n, nil
			}
			if err != ErrIncomplete {
				return nil, 0, err
			}
			if _, _, perr := frameNeedsBytes(s.buf[s.start:], s.maxFrameSize); perr != nil {
				return nil, 0, perr
			}
		}
		if err := s.refill(); err != nil {
			if err == io.EOF {
				if s.start < len(s.buf) {
					return nil, 0, io.ErrUnexpectedEOF
				}
				return nil, 0, io.EOF
			}
			return nil, 0, err
		}
	}
}

// consumeLenlessStream drains the remainder of the stream into a STREAM frame
// that carries no Length field.
func (s *StreamReader) consumeLenlessStream(header *StreamFrame, headerLen int) (Frame, int, error) {
	s.compact()
	total := len(s.buf)
	if int64(total) > s.maxFrameSize {
		return nil, 0, ErrFrameTooLarge
	}
	if err := checkOffsetLength(header.Offset, uint64(total-headerLen)); err != nil {
		return nil, 0, err
	}
	for {
		err := s.refill()
		if err == io.EOF {
			break
		}
		if err != nil {
			return nil, 0, err
		}
		if int64(len(s.buf)) > s.maxFrameSize {
			return nil, 0, ErrFrameTooLarge
		}
		if err := checkOffsetLength(header.Offset, uint64(len(s.buf)-headerLen)); err != nil {
			return nil, 0, err
		}
	}
	data := s.buf[headerLen:]
	header.Data = data
	n := len(s.buf)
	s.buf = s.buf[:0]
	s.start = 0
	return header, n, nil
}

// StreamWriter encodes frames onto an underlying io.Writer, buffering a single
// frame at a time so callers can write one frame per call without tiny
// syscalls concerns.
type StreamWriter struct {
	w   io.Writer
	buf []byte
}

// NewStreamWriter wraps w.
func NewStreamWriter(w io.Writer) *StreamWriter {
	return &StreamWriter{w: w, buf: make([]byte, 0, 256)}
}

// Reset replaces the underlying writer and retains the scratch buffer.
func (s *StreamWriter) Reset(w io.Writer) {
	s.w = w
	s.buf = s.buf[:0]
}

// WriteFrame encodes f and writes it in a single Write call.
func (s *StreamWriter) WriteFrame(f Frame) (int, error) {
	buf, err := AppendFrame(s.buf[:0], f)
	if err != nil {
		return 0, err
	}
	n, err := s.w.Write(buf)
	s.buf = buf[:0]
	return n, err
}
