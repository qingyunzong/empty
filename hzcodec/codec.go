// Package hzcodec implements a streaming codec for the Hazelcast Open Binary
// Client protocol frame layout.
//
// Every frame on the wire starts with a fixed six-byte header:
//
//	uint32 big-endian frame length (header included, minimum 6)
//	uint16 big-endian frame flags
//
// followed by (frame length - 6) content bytes. A message is a sequence of
// frames terminated by a frame carrying the final flag. Begin/end frames are
// empty marker frames used for nested composite types and must be paired.
//
// The Decoder is stateful and intended to be owned by a single connection
// goroutine; it is safe against truncated, adversarial and arbitrarily split
// input and never panics on malformed data. All retained data is bounded by
// the configured MaxMessageSize (default 4 MiB).
package hzcodec

import (
	"encoding/binary"
	"errors"
	"fmt"
)

// HeaderLen is the fixed size in bytes of every frame header.
const HeaderLen = 6

// DefaultMaxMessageSize is the default upper bound for a single message and
// for every internally retained buffer.
const DefaultMaxMessageSize = 4 << 20 // 4 MiB

// DefaultMaxDepth is the default maximum nesting depth of begin/end groups.
const DefaultMaxDepth = 100

// Frame flag bits as defined by the Hazelcast Open Binary Client protocol.
const (
	// FlagBegin marks the start of a nested composite frame. Begin frames
	// always carry an empty content and no other flags.
	FlagBegin uint16 = 1 << 0
	// FlagEnd marks the end of a nested composite frame. End frames always
	// carry an empty content and no other flags.
	FlagEnd uint16 = 1 << 1
	// FlagFinal marks the final frame of a message. It is only legal on a
	// content frame.
	FlagFinal uint16 = 1 << 2
	// FlagUnfragmented marks the initial frame of an unfragmented message.
	// It is only legal on the first frame of a message.
	FlagUnfragmented uint16 = 1 << 3
)

// knownFlagMask covers every flag bit defined above. Any other bit set is a
// protocol violation.
const knownFlagMask uint16 = FlagBegin | FlagEnd | FlagFinal | FlagUnfragmented

// Sentinel errors. Use errors.Is to match them against the returned *Error.
var (
	// ErrFrameLength is returned when a declared frame length is smaller than
	// the six-byte header or larger than the configured message limit.
	ErrFrameLength = errors.New("hzcodec: illegal frame length")
	// ErrFlags is returned on unknown flag bits or illegal flag combinations.
	ErrFlags = errors.New("hzcodec: illegal frame flags")
	// ErrEmptyFrame is returned on empty-frame marker abuse: a content frame
	// without payload, or a begin/end marker carrying payload or extra flags.
	ErrEmptyFrame = errors.New("hzcodec: illegal empty frame")
	// ErrGroup is returned on unpaired begin/end markers.
	ErrGroup = errors.New("hzcodec: unpaired group marker")
	// ErrDepth is returned when begin/end nesting exceeds MaxDepth.
	ErrDepth = errors.New("hzcodec: group nesting depth exceeded")
	// ErrMessageSize is returned when a message exceeds MaxMessageSize.
	ErrMessageSize = errors.New("hzcodec: message size exceeded")
	// ErrTruncated is returned when the stream ends inside a frame or in the
	// middle of a message.
	ErrTruncated = errors.New("hzcodec: truncated stream")
	// ErrMessage is returned on structurally invalid messages presented to the
	// encoder.
	ErrMessage = errors.New("hzcodec: invalid message")
)

// Frame is a single protocol frame. Content may be nil for begin/end marker
// frames; content frames always carry at least one byte.
type Frame struct {
	Flags   uint16
	Content []byte
}

// Message is an ordered sequence of frames making up one protocol message.
type Message []Frame

// NewFrame builds a content frame with the given flags and payload.
func NewFrame(flags uint16, content []byte) Frame {
	return Frame{Flags: flags, Content: content}
}

// BeginFrame returns the empty marker frame opening a nested group.
func BeginFrame() Frame { return Frame{Flags: FlagBegin} }

// EndFrame returns the empty marker frame closing a nested group.
func EndFrame() Frame { return Frame{Flags: FlagEnd} }

// Error wraps a protocol violation with the absolute byte offset in the input
// stream at which it was detected. The offset is independent of how the input
// was split across Write calls.
type Error struct {
	Op     string
	Offset int64
	Err    error
}

func (e *Error) Error() string {
	return fmt.Sprintf("hzcodec: %s: %s at offset %d", e.Op, e.Err.Error(), e.Offset)
}

// Unwrap exposes the wrapped sentinel error for errors.Is/errors.As.
func (e *Error) Unwrap() error { return e.Err }

// Config holds decoder and encoder limits.
type Config struct {
	// MaxMessageSize bounds the wire size of a single message. Every retained
	// byte buffer is capped at this value. Defaults to DefaultMaxMessageSize.
	MaxMessageSize int
	// MaxDepth bounds nested begin/end groups. Defaults to DefaultMaxDepth.
	MaxDepth int
}

// Option customizes a Decoder or StreamEncoder.
type Option func(*Config)

// WithMaxMessageSize overrides the maximum message size in bytes. The value
// must be at least HeaderLen and at most 4 GiB-1.
func WithMaxMessageSize(n int) Option {
	return func(c *Config) { c.MaxMessageSize = n }
}

// WithMaxDepth overrides the maximum begin/end nesting depth.
func WithMaxDepth(n int) Option {
	return func(c *Config) { c.MaxDepth = n }
}

func resolveConfig(opts []Option) (Config, error) {
	c := Config{MaxMessageSize: DefaultMaxMessageSize, MaxDepth: DefaultMaxDepth}
	for _, opt := range opts {
		opt(&c)
	}
	if c.MaxMessageSize < HeaderLen || c.MaxMessageSize > 0xffffffff {
		return Config{}, fmt.Errorf("hzcodec: MaxMessageSize must be within [%d, %d]", HeaderLen, int64(0xffffffff))
	}
	if c.MaxDepth < 1 {
		return Config{}, errors.New("hzcodec: MaxDepth must be at least 1")
	}
	return c, nil
}

// Decoder parses a continuous Hazelcast client byte stream. A Decoder keeps no
// goroutines and is not safe for concurrent use; allocate one per connection.
//
// All retained data is bounded: the single accumulation buffer never exceeds
// Config.MaxMessageSize bytes and frame metadata is O(number of frames) with a
// fixed per-frame footprint.
type Decoder struct {
	maxSize  int
	maxDepth int

	// raw holds the validated frames of the in-progress message (the prefix
	// up to parsed) immediately followed by not-yet-parsed stream bytes.
	raw        []byte
	parsed     int
	off        []uint32 // start offset of every validated frame within raw
	flg        []uint16 // parallel frame flags
	depth      int
	frameStart int64 // stream offset of the frame currently being validated
	fatal      *Error
	// offset is the total number of stream bytes accepted so far.
	offset int64
}

// NewDecoder creates a Decoder with the given limits.
func NewDecoder(opts ...Option) (*Decoder, error) {
	c, err := resolveConfig(opts)
	return &Decoder{maxSize: c.MaxMessageSize, maxDepth: c.MaxDepth}, err
}

// Reset returns the decoder to its initial state while reusing allocated
// capacity. A poisoned decoder can be reset and reused.
func (d *Decoder) Reset() {
	d.raw = d.raw[:0]
	d.off = d.off[:0]
	d.flg = d.flg[:0]
	d.parsed = 0
	d.depth = 0
	d.frameStart = 0
	d.fatal = nil
	d.offset = 0
}

// Offset returns the absolute number of stream bytes consumed. After a
// protocol error it stays at the byte position where the violation was
// detected.
func (d *Decoder) Offset() int64 { return d.offset }

// Write feeds arbitrary chunks of the connection byte stream. Complete messages
// are returned in msgs; n reports how many bytes of p were accepted. The
// result is identical regardless of how the stream is split across calls.
//
// On a protocol violation the decoder becomes poisoned: the same error is
// returned by every subsequent Write and Close, and no further bytes are
// accepted.
func (d *Decoder) Write(p []byte) (msgs []Message, accepted int, err error) {
	if d.fatal != nil {
		return nil, 0, d.fatal
	}
	startOffset := d.offset

	for len(p) > 0 {
		room := d.maxSize - len(d.raw)
		if room <= 0 {
			// Valid streams always make frame progress before reaching the
			// cap; reaching it with no progress means an oversize message.
			rejectAt := d.frameStart
			if len(d.raw)-d.parsed < HeaderLen {
				rejectAt = d.offset - int64(len(d.raw)-d.parsed)
			}
			return msgs, int(d.fail(ErrMessageSize, rejectAt).Offset), d.fatal
		}
		take := len(p)
		if take > room {
			take = room
		}
		d.raw = appendExact(d.raw, p[:take]...)
		p = p[take:]
		d.offset += int64(take)

		msgs, err = d.parseFrames(msgs)
		if err != nil {
			// n reports the stream position of the violation, independent of
			// how many bytes this particular call buffered internally.
			return msgs, int(d.offset), err
		}
	}
	return msgs, int(d.offset - startOffset), nil
}

// Close signals end of stream. It returns ErrTruncated when bytes of a frame or
// a message without the final flag remain, and any earlier fatal error
// otherwise.
func (d *Decoder) Close() error {
	if d.fatal != nil {
		return d.fatal
	}
	if d.parsed > 0 || len(d.raw) > d.parsed {
		rejectAt := d.offset - int64(len(d.raw)-d.parsed)
		return d.fail(ErrTruncated, rejectAt)
	}
	return nil
}

// fail poisons the decoder. rejectAt is the absolute stream offset at which
// the violating frame (or truncated region) begins, so it never depends on
// how the stream was split across Write calls.
func (d *Decoder) fail(sentinel error, rejectAt int64) *Error {
	d.fatal = &Error{Op: "decode", Offset: rejectAt, Err: sentinel}
	// Roll the consumed-position back to the violation so Write's accepted
	// byte count equals the reject position for every input split.
	d.offset = rejectAt
	return d.fatal
}

// parse consumes every complete frame available in raw. Emitted messages are
// appended to out.
// parseFrames consumes every complete frame available in raw. Emitted
// messages are appended to out.
func (d *Decoder) parseFrames(out []Message) ([]Message, error) {
	for {
		if len(d.raw)-d.parsed < HeaderLen {
			return out, nil
		}
		// Absolute stream offset of the frame header currently inspected.
		d.frameStart = d.offset - int64(len(d.raw)-d.parsed)
		hdr := d.raw[d.parsed:]
		frameLen := int(binary.BigEndian.Uint32(hdr[0:4]))
		flags := binary.BigEndian.Uint16(hdr[4:6])

		if frameLen < HeaderLen || frameLen > d.maxSize {
			return out, d.fail(ErrFrameLength, d.frameStart)
		}
		if flags&^knownFlagMask != 0 {
			return out, d.fail(ErrFlags, d.frameStart)
		}

		isBegin := flags&FlagBegin != 0
		isEnd := flags&FlagEnd != 0
		contentLen := frameLen - HeaderLen

		if isBegin || isEnd {
			// Marker frames must be exactly begin or end, alone and empty.
			if flags != FlagBegin && flags != FlagEnd {
				return out, d.fail(ErrEmptyFrame, d.frameStart)
			}
			if contentLen != 0 {
				return out, d.fail(ErrEmptyFrame, d.frameStart)
			}
			if isBegin {
				if d.depth >= d.maxDepth {
					return out, d.fail(ErrDepth, d.frameStart)
				}
			} else if d.depth == 0 {
				return out, d.fail(ErrGroup, d.frameStart)
			}
		} else if contentLen == 0 {
			// A non-marker frame must carry payload.
			return out, d.fail(ErrEmptyFrame, d.frameStart)
		}

		if !isBegin && !isEnd && flags&FlagUnfragmented != 0 && len(d.off) > 0 {
			return out, d.fail(ErrFlags, d.frameStart)
		}

		if len(d.raw)-d.parsed < frameLen {
			// Full frame not available yet; wait for more stream bytes.
			return out, nil
		}

		msgSize := d.parsed + frameLen
		if msgSize > d.maxSize {
			return out, d.fail(ErrMessageSize, d.frameStart)
		}

		d.off = append(d.off, uint32(d.parsed))
		d.flg = append(d.flg, flags)
		d.parsed = msgSize
		if isBegin {
			d.depth++
		} else if isEnd {
			d.depth--
		}

		if flags&FlagFinal != 0 {
			if d.depth != 0 {
				return out, d.fail(ErrGroup, d.frameStart)
			}
			out = append(out, d.emit())
		}
	}
}

// emit builds the finished message from the validated raw prefix and hands
// ownership of the backing array to it. Remaining unparsed bytes are moved
// into a fresh, exactly sized buffer.
func (d *Decoder) emit() Message {
	end := d.parsed
	frames := make([]Frame, len(d.off))
	for i, start := range d.off {
		frameEnd := end
		if i+1 < len(d.off) {
			frameEnd = int(d.off[i+1])
		}
		content := d.raw[int(start)+HeaderLen : frameEnd]
		frames[i] = Frame{Flags: d.flg[i], Content: content}
	}

	tail := d.raw[end:]
	if len(tail) == 0 {
		d.raw = make([]byte, 0)
	} else {
		next := make([]byte, len(tail))
		copy(next, tail)
		d.raw = next
	}
	d.parsed = 0
	d.off = d.off[:0]
	d.flg = d.flg[:0]
	d.depth = 0
	return frames
}

// appendExact appends src to buf, allocating an exactly sized backing array
// when growth is required so retained capacity never overshoots.
func appendExact(buf []byte, src ...byte) []byte {
	if cap(buf)-len(buf) >= len(src) {
		return append(buf, src...)
	}
	next := make([]byte, len(buf)+len(src))
	copy(next, buf)
	copy(next[len(buf):], src)
	return next
}
