package nsqcodec

import (
	"bytes"
	"encoding/binary"
	"errors"
	"io"
	"strconv"
)

// compactThreshold is the consumed-prefix size that triggers buffer
// reclamation. Compaction copies only the unparsed suffix, so total copying
// stays linear in stream throughput even when a buffer holds thousands of
// tiny records.
const compactThreshold = 32 << 10

// Stream is a push-style streaming decoder. Feed arbitrary byte chunks
// (including one byte at a time) and call Decode repeatedly until it returns
// ErrNeedMore. A Stream is not safe for concurrent use.
type Stream struct {
	cfg Config

	// buf accumulates wire bytes. The unparsed suffix is
	// buf[pos:len(buf)]; the consumed prefix buf[:pos] is reclaimed by
	// compactIfNeeded at the start of a later Decode.
	buf []byte
	pos int

	// streamOff is the total number of wire bytes committed across records.
	streamOff int64
	magicSeen bool
	fatal     error

	// Reused record and token storage to keep the hot path allocation-free.
	rec      Record
	mpub     MPUB
	argStore [][]byte
}

// NewStream creates a push decoder for cfg.
func NewStream(cfg Config) *Stream {
	cfg = cfg.normalized()
	return &Stream{cfg: cfg}
}

// Config returns the normalized configuration in effect.
func (s *Stream) Config() Config { return s.cfg }

// Feed appends a chunk of wire bytes to the parser. The chunk is copied, so
// p may be reused or modified after Feed returns.
func (s *Stream) Feed(p []byte) {
	if len(p) == 0 {
		return
	}
	s.buf = append(s.buf, p...)
}

// Write implements io.Writer by feeding p. It always reports len(p) bytes
// accepted; decoding errors are surfaced by Decode.
func (s *Stream) Write(p []byte) (int, error) {
	s.Feed(p)
	return len(p), nil
}

// Pending returns the number of unparsed bytes currently buffered.
func (s *Stream) Pending() int { return len(s.buf) - s.pos }

// Fatal returns the terminal framing error, if the stream has died.
func (s *Stream) Fatal() error { return s.fatal }

// Decode decodes the next complete record.
//
// It returns ErrNeedMore when the buffered bytes are insufficient; Feed more
// bytes and retry. A fully framed record with a semantic payload violation
// is returned together with a *ProtocolError wrapping the relevant sentinel;
// the stream remains aligned and the next Decode continues. A fatal framing
// violation returns a nil record and a non-nil error and terminates the
// Stream.
//
// The returned *Record points at Stream-internal storage and is reused by
// the next Decode; call Record.Clone to retain it.
func (s *Stream) Decode() (*Record, error) {
	if s.fatal != nil {
		return nil, s.fatal
	}
	s.compactIfNeeded()

	s.rec = Record{}
	s.rec.Offset = s.streamOff
	s.argStore = s.argStore[:0]

	var consumed int
	var err error
	switch {
	case s.cfg.Mode == ModeClient && !s.cfg.SkipMagic && !s.magicSeen:
		consumed, err = s.decodeMagic()
		if err == nil {
			s.magicSeen = true
		}
	case s.cfg.Mode == ModeClient:
		consumed, err = s.decodeCommand()
	default:
		consumed, err = s.decodeFrame()
	}
	if err != nil {
		if errors.Is(err, ErrNeedMore) {
			return nil, ErrNeedMore
		}
		return nil, err
	}

	s.pos += consumed
	s.streamOff += int64(consumed)
	return &s.rec, s.rec.Err
}

// compactIfNeeded moves the unparsed suffix to the front once the consumed
// prefix reaches compactThreshold. It runs at the start of Decode, after the
// caller has consumed the previously returned record.
func (s *Stream) compactIfNeeded() {
	if s.pos < compactThreshold {
		return
	}
	remaining := copy(s.buf, s.buf[s.pos:])
	s.buf = s.buf[:remaining]
	s.pos = 0
}

// ensureCapacity grows the backing array to at least need bytes of capacity
// while preserving the current length. It is called only after a length
// declaration passed validation, so need is bounded by MaxFrameSize plus a
// small header/line slack.
func (s *Stream) ensureCapacity(need int) {
	if need <= cap(s.buf) {
		return
	}
	grown := make([]byte, len(s.buf), need)
	copy(grown, s.buf)
	s.buf = grown
}

func (s *Stream) decodeMagic() (int, error) {
	b := s.buf[s.pos:]
	if len(b) < MagicSize {
		return 0, ErrNeedMore
	}
	if b[0] != Magic[0] || b[1] != Magic[1] || b[2] != Magic[2] || b[3] != Magic[3] {
		err := protocolError("magic", s.streamOff, ErrBadMagic, "got % x", b[:MagicSize])
		s.fatal = err
		return 0, err
	}
	s.rec.Kind = KindMagic
	s.rec.Magic = b[:MagicSize]
	return MagicSize, nil
}

func (s *Stream) decodeCommand() (int, error) {
	b := s.buf[s.pos:]
	nl := bytes.IndexByte(b, '\n')
	if nl < 0 {
		if len(b) > MaxCommandLine {
			err := protocolError("command", s.streamOff, ErrLineTooLong,
				"no LF within %d bytes", MaxCommandLine)
			s.fatal = err
			return 0, err
		}
		return 0, ErrNeedMore
	}

	line := b[:nl]
	lineEnd := nl + 1
	tokens := tokenizeASCII(line, s.argStore)
	s.argStore = tokens

	s.rec.Kind = KindCommand
	s.rec.Line = line

	if len(tokens) == 0 {
		s.rec.Err = protocolError("command", s.rec.Offset, ErrEmptyLine, "blank line")
		return lineEnd, nil
	}

	name := tokens[0]
	params := tokens[1:]
	s.rec.Command = string(name)
	s.rec.Args = params

	if commandHasBody(name) {
		return s.decodeBodyCommand(name, params, b, lineEnd)
	}

	s.parseLineCommand(name, params)
	return lineEnd, nil
}

// decodeBodyCommand handles IDENTIFY/PUB/MPUB: after the LF comes a
// big-endian uint32 body length followed by the body.
func (s *Stream) decodeBodyCommand(name []byte, params [][]byte, b []byte, lineEnd int) (int, error) {
	if len(b) < lineEnd+4 {
		return 0, ErrNeedMore
	}
	bodyLen := int(binary.BigEndian.Uint32(b[lineEnd : lineEnd+4]))
	if bodyLen > s.cfg.MaxFrameSize {
		err := protocolError(string(name), s.rec.Offset, ErrFrameTooLarge,
			"body length %d exceeds MaxFrameSize %d", bodyLen, s.cfg.MaxFrameSize)
		s.fatal = err
		return 0, err
	}

	end := lineEnd + 4 + bodyLen
	s.ensureCapacity(s.pos + end)
	b = s.buf[s.pos:]
	if len(b) < end {
		return 0, ErrNeedMore
	}
	body := b[lineEnd+4 : end]
	s.rec.Body = body

	s.parseBodyCommand(name, params, body)
	return end, nil
}

func (s *Stream) parseBodyCommand(name []byte, params [][]byte, body []byte) {
	rec := &s.rec
	switch string(name) {
	case CmdPUB:
		if len(params) < 1 {
			rec.Err = protocolError(CmdPUB, rec.Offset, ErrEmptyLine, "missing topic")
			return
		}
		rec.Topic = params[0]
	case CmdMPUB:
		if len(params) < 1 {
			rec.Err = protocolError(CmdMPUB, rec.Offset, ErrEmptyLine, "missing topic")
			return
		}
		rec.Topic = params[0]
		count, _, validateErr := ValidateMPUB(body)
		s.mpub = MPUB{Count: count, raw: body, pos: 4}
		rec.MPUB = &s.mpub
		if validateErr != nil {
			if pe, ok := validateErr.(*ProtocolError); ok {
				pe.Offset = rec.Offset
			}
			rec.Err = validateErr
		}
	case CmdIdentify:
		// The body is the client's JSON identification payload; it is
		// exposed verbatim as Record.Body.
	default:
		// commandHasBody gates the call; nothing else reaches here.
	}
}

func (s *Stream) parseLineCommand(name []byte, params [][]byte) {
	rec := &s.rec
	switch string(name) {
	case CmdRDY:
		if len(params) < 1 {
			rec.Err = protocolError(CmdRDY, rec.Offset, ErrBadMessageID, "missing count")
			return
		}
		count, err := strconv.ParseInt(string(params[0]), 10, 64)
		if err != nil || count < 0 {
			rec.Err = protocolError(CmdRDY, rec.Offset, ErrFrameLength,
				"invalid RDY count %q", params[0])
			return
		}
		rec.RDY = count
	case CmdFIN, CmdTOUCH:
		if len(params) < 1 {
			rec.Err = protocolError(string(name), rec.Offset, ErrBadMessageID, "missing message id")
			return
		}
		rec.RawID = params[0]
		id, err := ParseMessageID(string(params[0]))
		if err != nil {
			rec.Err = protocolError(string(name), rec.Offset, ErrBadMessageID,
				"token %q is %d bytes", params[0], len(params[0]))
			return
		}
		rec.ID = id
	case CmdREQ:
		if len(params) < 2 {
			rec.Err = protocolError(CmdREQ, rec.Offset, ErrBadMessageID, "requires <id> <timeout>")
			return
		}
		rec.RawID = params[0]
		id, err := ParseMessageID(string(params[0]))
		if err != nil {
			rec.Err = protocolError(CmdREQ, rec.Offset, ErrBadMessageID,
				"token %q is %d bytes", params[0], len(params[0]))
		} else {
			rec.ID = id
		}
		timeout, err := strconv.ParseInt(string(params[1]), 10, 64)
		if err != nil || timeout < 0 {
			rec.Err = protocolError(CmdREQ, rec.Offset, ErrFrameLength,
				"invalid timeout %q", params[1])
			return
		}
		rec.Timeout = timeout
	case CmdSUB:
		if len(params) >= 1 {
			rec.Topic = params[0]
		}
	case CmdNOP, CmdCLS:
		// No structured payload.
	default:
		// Unknown commands are still recorded with their raw tokens; an
		// auditor can inspect Record.Command/Line/Args.
	}
}

func (s *Stream) decodeFrame() (int, error) {
	b := s.buf[s.pos:]
	if len(b) < 4 {
		return 0, ErrNeedMore
	}
	size := binary.BigEndian.Uint32(b[:4])

	// size covers the 4-byte type field plus payload. Values below 4 are
	// impossible; high-bit-set values (negative int32 on the wire) exceed
	// MaxFrameSize and are rejected before any allocation.
	if size < 4 {
		err := protocolError("frame", s.streamOff, ErrFrameLength,
			"declared size %d is smaller than the 4-byte type field", size)
		s.fatal = err
		return 0, err
	}
	if int(size) > s.cfg.MaxFrameSize {
		err := protocolError("frame", s.streamOff, ErrFrameTooLarge,
			"declared frame size %d exceeds MaxFrameSize %d (0x%08x)",
			size, s.cfg.MaxFrameSize, size)
		s.fatal = err
		return 0, err
	}

	end := 4 + int(size)
	s.ensureCapacity(s.pos + end)
	b = s.buf[s.pos:]
	if len(b) < end {
		return 0, ErrNeedMore
	}

	frameType := FrameType(binary.BigEndian.Uint32(b[4:8]))
	data := b[8:end]

	s.rec.Kind = KindFrame
	s.rec.FrameType = frameType
	s.rec.FrameData = data

	switch frameType {
	case FrameMessage:
		s.decodeMessageData(data)
	case FrameResponse, FrameError:
		// Opaque text/JSON payload exposed via FrameData.
	default:
		s.rec.Err = protocolError("frame", s.rec.Offset, ErrUnknownFrameType,
			"frame type %d", uint32(frameType))
	}
	return end, nil
}

// messageFixedHeader is timestamp(8) + attempts(2) + MessageID(16) +
// body length(4).
const messageFixedHeader = 8 + 2 + MsgIDSize + 4 // 30

func (s *Stream) decodeMessageData(data []byte) {
	rec := &s.rec
	if len(data) < messageFixedHeader {
		rec.Err = protocolError("MESSAGE", rec.Offset, ErrMessageLayout,
			"frame data is %d bytes, fixed header requires %d", len(data), messageFixedHeader)
		return
	}

	rec.Timestamp = int64(binary.BigEndian.Uint64(data[0:8]))
	rec.Attempts = binary.BigEndian.Uint16(data[8:10])
	copy(rec.MessageID[:], data[10:10+MsgIDSize])
	bodyLen := binary.BigEndian.Uint32(data[10+MsgIDSize : messageFixedHeader])
	bodyStart := messageFixedHeader
	remaining := len(data) - bodyStart

	if uint64(bodyLen) > uint64(remaining) {
		rec.MessageBody = data[bodyStart:]
		rec.Err = protocolError("MESSAGE", rec.Offset, ErrMessageLayout,
			"declared body length %d exceeds remaining %d bytes", bodyLen, remaining)
		return
	}
	rec.MessageBody = data[bodyStart : bodyStart+int(bodyLen)]
	if int(bodyLen) != remaining {
		rec.Err = protocolError("MESSAGE", rec.Offset, ErrMessageLayout,
			"body length %d does not match frame payload (%d body bytes available)",
			bodyLen, remaining)
	}
}

// tokenizeASCII splits line on ASCII spaces and tabs / CR, appending token
// views to dst and returning the resulting slice. It never allocates token
// byte storage: tokens alias line.
func tokenizeASCII(line []byte, dst [][]byte) [][]byte {
	dst = dst[:0]
	i := 0
	for i < len(line) {
		for i < len(line) && isASCIISpace(line[i]) {
			i++
		}
		start := i
		for i < len(line) && !isASCIISpace(line[i]) {
			i++
		}
		if start < i {
			dst = append(dst, line[start:i])
		}
	}
	return dst
}

func isASCIISpace(b byte) bool {
	return b == ' ' || b == '\t' || b == '\r' || b == '\n' || b == '\v' || b == '\f'
}

func commandHasBody(name []byte) bool {
	switch string(name) {
	case CmdIdentify, CmdPUB, CmdMPUB:
		return true
	default:
		return false
	}
}

// Decoder is a pull-style streaming decoder over an io.Reader. It handles
// arbitrary TCP read chunk boundaries (including one-byte reads). A Decoder
// is not safe for concurrent use.
type Decoder struct {
	r     io.Reader
	s     *Stream
	chunk []byte
}

// NewDecoder creates a Decoder reading from r with cfg.
func NewDecoder(r io.Reader, cfg Config) *Decoder {
	cfg = cfg.normalized()
	return &Decoder{
		r:     r,
		s:     NewStream(cfg),
		chunk: make([]byte, cfg.ReadChunkSize),
	}
}

// NewCommandDecoder creates a client-to-server decoder expecting the
// leading "  V2" magic.
func NewCommandDecoder(r io.Reader) *Decoder {
	return NewDecoder(r, Config{Mode: ModeClient})
}

// NewFrameDecoder creates a server-to-client frame decoder.
func NewFrameDecoder(r io.Reader) *Decoder {
	return NewDecoder(r, Config{Mode: ModeServer})
}

// Stream exposes the underlying push parser (mostly useful for tests and
// integrations that drive feeding themselves).
func (d *Decoder) Stream() *Stream { return d.s }

// Next returns the next record. At a clean end of stream it returns
// io.EOF. A truncated final record returns io.ErrUnexpectedEOF. A fatal
// framing error is returned directly; a semantic per-record violation is
// returned together with a non-nil Record (see Record.Err).
//
// The returned Record is reused on the next call; clone it with
// Record.Clone if it must outlive the call.
func (d *Decoder) Next() (*Record, error) {
	for {
		rec, err := d.s.Decode()
		if err == nil {
			return rec, nil
		}
		if !errors.Is(err, ErrNeedMore) {
			return rec, err
		}

		n, readErr := d.r.Read(d.chunk)
		if n > 0 {
			d.s.Feed(d.chunk[:n])
		}
		if readErr != nil {
			if errors.Is(readErr, io.EOF) {
				return d.drainAtEOF()
			}
			return nil, readErr
		}
		if n == 0 {
			// io.Reader implementations must not return (0, nil); guard
			// against a misbehaving reader that would spin the loop.
			return nil, io.EOF
		}
	}
}

// drainAtEOF performs one final parse attempt after the reader reported EOF.
func (d *Decoder) drainAtEOF() (*Record, error) {
	rec, err := d.s.Decode()
	if err == nil {
		return rec, nil
	}
	if errors.Is(err, ErrNeedMore) {
		if d.s.Pending() == 0 {
			return nil, io.EOF
		}
		return nil, io.ErrUnexpectedEOF
	}
	return rec, err
}
