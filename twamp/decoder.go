package twamp

import (
	"errors"
	"io"
)

// Profile selects the connection grammar used by a Decoder.  A real TWAMP
// control connection is full-duplex and has one byte stream per direction;
// instantiate one Decoder per direction with the matching profile.
type Profile uint8

const (
	// ProfileCanonical decodes a concatenated full control script in protocol
	// order: Server Greeting, Client Response, Server-Start, then a session
	// loop where frames are dispatched by command byte (0x00 =>
	// Accept-Session with Accept=OK, 5 => Request-TW-Session, 2 =>
	// Start-Sessions, 3 => Stop-Sessions).  It is intended for byte-stream
	// fixture/equivalence processing and for logs that concatenate both
	// directions in handshake order.
	ProfileCanonical Profile = iota
	// ProfileServer decodes the server->client direction:
	// Server Greeting, Server-Start, then Accept-Session frames (fixed 48
	// octets each).
	ProfileServer
	// ProfileClient decodes the client->server direction:
	// Client Response, then Request/Start/Stop commands dispatched by their
	// command number.
	ProfileClient
)

// frameParser decodes one exact-size frame.
type frameParser func([]byte) (Message, error)

type frameSpec struct {
	size  int
	kind  Kind
	parse frameParser
}

type decodeStage uint8

const (
	stageHandshake decodeStage = iota
	stageSession
)

// Decoder is a streaming, bounded-cache TWAMP-Control decoder.  It reads from
// an io.Reader and returns one Message per Decode call.  Framing is purely
// based on fixed sizes and the protocol phase, so coalesced and truncated
// reads (and arbitrary chunk boundaries) never cause delimiter drift.
//
// A Decoder is not safe for concurrent use by multiple goroutines; platform
// code should create one Decoder per control connection/direction.  The
// package itself is safe to use concurrently from many goroutines each with
// its own Decoder.
type Decoder struct {
	r         io.Reader
	maxBuffer int
	profile   Profile

	buf     []byte
	scratch [minReadChunk]byte

	stage     decodeStage
	hsIndex   int
	frameSize int
	kind      Kind
	parse     frameParser

	frameStart int64
	offset     int64
	bytesRead  int64
	frames     int64

	sticky error
}

// Option configures a Decoder.
type Option func(*Decoder)

// WithMaxBuffer sets the maximum number of unparsed bytes retained by the
// decoder cache.  The default is DefaultMaxBuffer (4 MiB).  Values smaller
// than the largest frame (176) make decoding impossible and produce
// ErrBufferLimit.
func WithMaxBuffer(n int) Option {
	return func(d *Decoder) {
		if n > 0 {
			d.maxBuffer = n
		}
	}
}

// WithProfile selects the direction/grammar profile (default
// ProfileCanonical).
func WithProfile(p Profile) Option {
	return func(d *Decoder) { d.profile = p }
}

// NewDecoder creates a streaming decoder reading from r.
func NewDecoder(r io.Reader, opts ...Option) *Decoder {
	d := &Decoder{
		r:         r,
		maxBuffer: DefaultMaxBuffer,
		profile:   ProfileCanonical,
	}
	for _, opt := range opts {
		opt(d)
	}
	return d
}

// Sticky returns a terminal error that stopped the stream (io.EOF at a clean
// boundary, truncation, unknown command or buffer limit), or nil when the
// decoder can continue after a non-fatal frame rejection.
func (d *Decoder) Sticky() error { return d.sticky }

// Offset returns the total number of stream bytes consumed as complete
// frames.
func (d *Decoder) Offset() int64 { return d.offset }

// BytesRead returns the total number of bytes read from the underlying reader.
func (d *Decoder) BytesRead() int64 { return d.bytesRead }

// Frames returns the number of frame boundaries consumed (including frames
// that failed strict validation).
func (d *Decoder) Frames() int64 { return d.frames }

// Buffered returns the number of bytes currently held in the reassembly cache.
func (d *Decoder) Buffered() int { return len(d.buf) }

// MaxBuffer returns the configured cache cap.
func (d *Decoder) MaxBuffer() int { return d.maxBuffer }

// Decode returns the next control message.  At a clean end of stream it returns
// io.EOF.  A malformed but fully received fixed-size frame yields a
// *ProtocolError and the decoder advances to the next frame boundary; terminal
// framing failures (truncation, unknown command, buffer cap) stick and are
// returned by later Decode calls.
func (d *Decoder) Decode() (Message, error) {
	if d.sticky != nil {
		return nil, d.sticky
	}
	if d.r == nil {
		err := errors.New("twamp: decoder has no underlying reader")
		d.sticky = err
		return nil, err
	}

	if d.frameSize == 0 {
		if d.needsLeadingBytePeek() && len(d.buf) == 0 {
			if err := d.readMore(); err != nil {
				if !errors.Is(err, io.EOF) {
					d.sticky = err
					return nil, err
				}
				if len(d.buf) == 0 {
					d.sticky = io.EOF
					return nil, io.EOF
				}
				// EOF arrived together with trailing bytes; resolve the
				// frame and let the fill loop decide truncation.
			}
		}
		if err := d.resolveFrame(); err != nil {
			d.sticky = err
			return nil, err
		}
		if d.frameSize > d.maxBuffer {
			err := &ProtocolError{Kind: ErrBufferLimit, Offset: d.frameStart, Type: d.kind, Field: "max-buffer",
				Detail: "frame size " + itoa(d.frameSize) + " exceeds cache cap " + itoa(d.maxBuffer)}
			d.sticky = err
			return nil, err
		}
	}

	for len(d.buf) < d.frameSize {
		before := len(d.buf)
		err := d.readMore()
		if err != nil && !errors.Is(err, io.EOF) {
			d.sticky = err
			return nil, err
		}
		if len(d.buf) >= d.frameSize {
			break
		}
		if errors.Is(err, io.EOF) {
			if len(d.buf) == 0 {
				d.sticky = io.EOF
				return nil, io.EOF
			}
			pe := &ProtocolError{
				Kind:   ErrTruncated,
				Offset: d.frameStart,
				Type:   d.kind,
				Field:  "frame",
				Detail: "frame incomplete: have " + itoa(len(d.buf)) + " of " + itoa(d.frameSize) + " octets",
			}
			d.sticky = pe
			return nil, pe
		}
		if len(d.buf) == before {
			// A compliant Reader must block or return data; guard against a
			// pathological (0, nil) reader spinning the decoder.
			d.sticky = io.ErrNoProgress
			return nil, io.ErrNoProgress
		}
	}

	frame := d.buf[:d.frameSize]
	msg, parseErr := d.parse(frame)
	start := d.frameStart
	frameKind := d.kind
	d.consumeFrame()
	d.frames++

	if parseErr != nil {
		if pe := asProtocolError(parseErr); pe != nil {
			pe.Offset = start
			if pe.Type == KindUnknown {
				pe.Type = frameKind
			}
		}
		return nil, parseErr
	}
	return msg, nil
}

// DecodeAll decodes until io.EOF and returns all successfully decoded
// messages.  A protocol error stops decoding and is returned together with
// the messages decoded before it.
func (d *Decoder) DecodeAll() ([]Message, error) {
	var messages []Message
	for {
		msg, err := d.Decode()
		if err != nil {
			if errors.Is(err, io.EOF) {
				return messages, nil
			}
			return messages, err
		}
		messages = append(messages, msg)
	}
}

// DecodeStream is a convenience wrapper that decodes all messages from r with
// the given options.
func DecodeStream(r io.Reader, opts ...Option) ([]Message, error) {
	return NewDecoder(r, opts...).DecodeAll()
}

func (d *Decoder) needsLeadingBytePeek() bool {
	return d.stage == stageSession && d.profile != ProfileServer
}

// readMore reads one chunk into the reassembly buffer, never allowing the
// retained cache length to exceed maxBuffer.
func (d *Decoder) readMore() error {
	headroom := d.maxBuffer - len(d.buf)
	if headroom <= 0 {
		return &ProtocolError{Kind: ErrBufferLimit, Offset: d.frameStart, Field: "max-buffer",
			Detail: "decoder cache reached cap " + itoa(d.maxBuffer)}
	}
	chunk := minInt(minReadChunk, headroom)
	n, err := d.r.Read(d.scratch[:chunk])
	if n > 0 {
		d.buf = append(d.buf, d.scratch[:n]...)
		d.bytesRead += int64(n)
	}
	return err
}

func minInt(a, b int) int {
	if a < b {
		return a
	}
	return b
}

// resolveFrame determines the fixed frame size, kind and parser for the next
// frame boundary.
func (d *Decoder) resolveFrame() error {
	if d.stage == stageHandshake {
		spec, ok := d.handshakeSpec()
		if !ok {
			d.stage = stageSession
		} else {
			d.frameSize = spec.size
			d.kind = spec.kind
			d.parse = spec.parse
			return nil
		}
	}

	switch d.profile {
	case ProfileServer:
		d.frameSize = AcceptSessionSize
		d.kind = KindAcceptSession
		d.parse = func(b []byte) (Message, error) { return ParseAcceptSession(b) }
		return nil
	case ProfileClient:
		return d.resolveCommand(false)
	case ProfileCanonical:
		return d.resolveCommand(true)
	default:
		return &ProtocolError{Kind: ErrPhase, Offset: d.frameStart, Detail: "unknown profile"}
	}
}

// resolveCommand dispatches session frames by the command number in byte 0.
// In canonical mode a leading zero is interpreted as an Accept-Session with
// Accept=OK (the ordered full-script fixture uses accept code 0).
func (d *Decoder) resolveCommand(canonical bool) error {
	if len(d.buf) < 1 {
		return &ProtocolError{Kind: ErrTruncated, Offset: d.frameStart, Type: d.kind, Detail: "missing command byte"}
	}
	cmd := d.buf[0]
	switch cmd {
	case CommandRequestTWSession:
		d.frameSize = RequestSessionSize
		d.kind = KindRequestSession
		d.parse = func(b []byte) (Message, error) { return ParseRequestSession(b) }
		return nil
	case CommandStartSessions:
		d.frameSize = StartSessionsSize
		d.kind = KindStartSessions
		d.parse = func(b []byte) (Message, error) { return ParseSessionControl(b) }
		return nil
	case CommandStopSessions:
		d.frameSize = StopSessionsSize
		d.kind = KindStopSessions
		d.parse = func(b []byte) (Message, error) { return ParseSessionControl(b) }
		return nil
	case 0:
		if canonical {
			d.frameSize = AcceptSessionSize
			d.kind = KindAcceptSession
			d.parse = func(b []byte) (Message, error) { return ParseAcceptSession(b) }
			return nil
		}
	}
	return &ProtocolError{
		Kind:   ErrCommand,
		Offset: d.frameStart,
		Field:  "command",
		Detail: "unexpected/forbidden TWAMP command number " + itoa(int(cmd)),
	}
}

// handshakeSpec returns the expected handshake frame at hsIndex for profile.
func (d *Decoder) handshakeSpec() (frameSpec, bool) {
	switch d.profile {
	case ProfileServer:
		switch d.hsIndex {
		case 0:
			return frameSpec{ServerGreetingSize, KindServerGreeting, func(b []byte) (Message, error) {
				return ParseServerGreeting(b)
			}}, true
		case 1:
			return frameSpec{ServerStartSize, KindServerStart, func(b []byte) (Message, error) {
				return ParseServerStart(b)
			}}, true
		}
	case ProfileClient:
		if d.hsIndex == 0 {
			return frameSpec{ClientResponseSize, KindClientResponse, func(b []byte) (Message, error) {
				return ParseClientResponse(b)
			}}, true
		}
	case ProfileCanonical:
		switch d.hsIndex {
		case 0:
			return frameSpec{ServerGreetingSize, KindServerGreeting, func(b []byte) (Message, error) {
				return ParseServerGreeting(b)
			}}, true
		case 1:
			return frameSpec{ClientResponseSize, KindClientResponse, func(b []byte) (Message, error) {
				return ParseClientResponse(b)
			}}, true
		case 2:
			return frameSpec{ServerStartSize, KindServerStart, func(b []byte) (Message, error) {
				return ParseServerStart(b)
			}}, true
		}
	}
	return frameSpec{}, false
}

// consumeFrame removes the parsed frame prefix, shifts any coalesced trailing
// bytes to the front and advances the grammar.
func (d *Decoder) consumeFrame() {
	n := d.frameSize
	d.offset += int64(n)
	d.frameStart = d.offset
	if len(d.buf) > n {
		copy(d.buf, d.buf[n:])
		d.buf = d.buf[:len(d.buf)-n]
	} else {
		d.buf = d.buf[:0]
	}
	d.frameSize = 0
	d.kind = KindUnknown
	d.parse = nil

	if d.stage == stageHandshake {
		d.hsIndex++
		if _, ok := d.handshakeSpec(); !ok {
			d.stage = stageSession
		}
	}
}
