package lisp

import (
	"io"
)

// Config tunes a streaming Decoder. The zero value is replaced by safe
// defaults in NewDecoder.
type Config struct {
	// MaxFrameBytes bounds the bytes a single not-yet-complete frame may
	// buffer. Defaults to DefaultMaxFrameBytes (4 MiB).
	MaxFrameBytes int
	// MaxEncapsulationDepth bounds nested type-8 headers. Defaults to
	// DefaultMaxEncapsulationDepth.
	MaxEncapsulationDepth int
}

func (cfg *Config) withDefaults() Config {
	var c Config
	if cfg != nil {
		c = *cfg
	}
	if c.MaxFrameBytes <= 0 {
		c.MaxFrameBytes = DefaultMaxFrameBytes
	}
	if c.MaxEncapsulationDepth <= 0 {
		c.MaxEncapsulationDepth = DefaultMaxEncapsulationDepth
	}
	return c
}

// Decoder reassembles length-agnostic LISP control frames from an arbitrary
// byte stream. Feed bytes with Write and extract complete frames with Next;
// framing, counts and lengths are all validated against the buffered bytes, so
// no declared count can trigger oversized allocation.
//
// A Decoder is not safe for concurrent use; give each goroutine its own
// decoder. After a non-nil error the decoder is dead and must be Reset.
type Decoder struct {
	cfg       Config
	buf       []byte
	head      int
	frameBase int64
	fatal     error
}

// NewDecoder builds a Decoder with the given configuration (nil = defaults).
func NewDecoder(cfg *Config) *Decoder {
	return &Decoder{cfg: cfg.withDefaults()}
}

// Reset returns the decoder to its initial state, retaining its backing
// buffer for reuse.
func (d *Decoder) Reset() {
	d.buf = d.buf[:0]
	d.head = 0
	d.frameBase = 0
	d.fatal = nil
}

// StreamOffset reports how many stream bytes have been consumed into returned
// frames so far.
func (d *Decoder) StreamOffset() int64 { return d.frameBase }

// Buffered reports the bytes currently held while waiting for frame
// completion.
func (d *Decoder) Buffered() int { return len(d.buf) - d.head }

// Write appends stream bytes. It returns a KindMemoryLimit FrameError if
// accepting the data would let the pending frame grow beyond MaxFrameBytes;
// in that case the decoder enters a fatal state.
func (d *Decoder) Write(p []byte) (int, error) {
	if d.fatal != nil {
		return 0, d.fatal
	}
	if len(p) == 0 {
		return 0, nil
	}
	if d.Buffered()+len(p) > d.cfg.MaxFrameBytes {
		d.fatal = &FrameError{
			Offset: d.frameBase,
			Kind:   KindMemoryLimit,
			Detail: "frame buffering would exceed the configured memory limit",
		}
		return 0, d.fatal
	}
	// Compact away consumed head space before growing so the backing array
	// only ever holds unconsumed bytes plus the incoming chunk.
	if d.head > 0 {
		remaining := copy(d.buf, d.buf[d.head:])
		d.buf = d.buf[:remaining]
		d.head = 0
	}
	d.buf = append(d.buf, p...)
	return len(p), nil
}

// Next parses and returns one complete frame. It returns (nil, nil) when more
// bytes are required; a non-nil error is fatal and its Offset locates the
// first byte of the rejected frame in the stream.
func (d *Decoder) Next() (Message, error) {
	if d.fatal != nil {
		return nil, d.fatal
	}
	if d.Buffered() == 0 {
		return nil, nil
	}
	active := d.buf[d.head:]
	msg, n, err := decodeFrame(active, d.frameBase, 0, d.cfg.MaxEncapsulationDepth, false)
	if err != nil {
		fe := err.(*FrameError)
		// Leaf parsers already record the precise stream offset (including the
		// position inside nested encapsulations); fall back to the frame start
		// only when a parser did not attribute one.
		if fe.Offset == 0 && d.frameBase != 0 {
			fe.Offset = d.frameBase
		}
		if fe.Kind == KindTruncated {
			// A frame may legitimately span Write boundaries; keep buffering
			// until it completes or the memory ceiling rejects it.
			if d.Buffered() >= d.cfg.MaxFrameBytes {
				d.fatal = &FrameError{
					Offset: d.frameBase,
					Kind:   KindMemoryLimit,
					Detail: "incomplete frame already fills the entire memory budget",
				}
				return nil, d.fatal
			}
			return nil, nil
		}
		d.fatal = fe
		return nil, fe
	}
	d.consume(n)
	return msg, nil
}

func (d *Decoder) consume(n int) {
	d.frameBase += int64(n)
	d.head += n
	// Release fully drained backing storage so memory does not accumulate.
	if d.head == len(d.buf) {
		d.buf = d.buf[:0]
		d.head = 0
	}
}

// Close signals end of stream. Pending bytes that never formed a complete
// frame are reported as a truncated-frame error at the pending frame offset.
func (d *Decoder) Close() error {
	if d.fatal != nil {
		return d.fatal
	}
	if d.Buffered() > 0 {
		d.fatal = &FrameError{
			Offset: d.frameBase,
			Kind:   KindTruncated,
			Detail: "stream ended in the middle of a frame",
		}
		return d.fatal
	}
	return nil
}

// DecodeStream drains r through a Decoder and invokes handle for every frame
// in stream order. The first frame error or handler error terminates the run.
func DecodeStream(r io.Reader, cfg *Config, handle func(Message) error) error {
	d := NewDecoder(cfg)
	chunk := make([]byte, 32*1024)
	for {
		for {
			m, err := d.Next()
			if err != nil {
				return err
			}
			if m == nil {
				break
			}
			if err := handle(m); err != nil {
				return err
			}
		}
		n, rerr := r.Read(chunk)
		if n > 0 {
			if _, werr := d.Write(chunk[:n]); werr != nil {
				return werr
			}
		}
		if rerr != nil {
			if rerr == io.EOF {
				return d.Close()
			}
			return rerr
		}
	}
}
