package c37118

import (
	"bytes"
	"encoding/binary"
)

const (
	// DefaultMaxFrameSize bounds a single accepted frame. The protocol
	// maximum (65535) is the default.
	DefaultMaxFrameSize = MaxFrameSize
	// DefaultMaxBufferBytes bounds the decoder's working buffer per
	// connection: 4 MiB by default.
	DefaultMaxBufferBytes = 4 << 20
)

// Decoder incrementally decodes a C37.118.2 byte stream from one PMU
// connection. It is not safe for concurrent use; use one Decoder per
// connection.
//
// Usage:
//
//	d := c37118.NewDecoder()
//	for chunk := range chunks {
//		if _, err := d.Write(chunk); err != nil { ... }
//		for {
//			f, err := d.Next()
//			if err == c37118.ErrNeedMoreData { break }
//			if rej, ok := err.(*c37118.RejectError); ok { log(rej); continue }
//			handle(f)
//		}
//	}
//
// The sequence of frames and RejectError offsets produced depends only on
// the byte stream, never on how it was split across Write calls.
type Decoder struct {
	buf      []byte
	base     uint64 // absolute stream offset of buf[0]
	waste    int    // bytes dropped from the front of the backing array
	cfg      *ConfigFrame
	maxFrame int
	maxBuf   int

	garbagePending bool
	garbageStart   uint64
	garbageLen     uint64
}

// DecoderOption configures a Decoder.
type DecoderOption func(*Decoder)

// WithMaxFrameSize caps the accepted FRAMESIZE. Frames declaring a larger
// size are rejected. Clamped to [16, 65535].
func WithMaxFrameSize(n int) DecoderOption {
	return func(d *Decoder) {
		if n < minFrameSize {
			n = minFrameSize
		}
		if n > MaxFrameSize {
			n = MaxFrameSize
		}
		d.maxFrame = n
	}
}

// WithMaxBufferBytes caps the decoder working buffer. Write returns
// ErrBufferFull once accepting more bytes would exceed the limit.
func WithMaxBufferBytes(n int) DecoderOption {
	return func(d *Decoder) {
		if n < minFrameSize {
			n = minFrameSize
		}
		d.maxBuf = n
	}
}

// WithConfig installs a configuration frame used to interpret data frames.
func WithConfig(cfg *ConfigFrame) DecoderOption {
	return func(d *Decoder) { d.cfg = cfg }
}

// NewDecoder creates a streaming decoder with the given options.
func NewDecoder(opts ...DecoderOption) *Decoder {
	d := &Decoder{
		maxFrame: DefaultMaxFrameSize,
		maxBuf:   DefaultMaxBufferBytes,
	}
	for _, o := range opts {
		o(d)
	}
	if d.maxFrame > d.maxBuf {
		d.maxFrame = d.maxBuf
	}
	return d
}

// SetConfig installs the configuration used to interpret subsequent data
// frames. Decoded configuration frames also update it automatically.
func (d *Decoder) SetConfig(cfg *ConfigFrame) { d.cfg = cfg }

// Config returns the configuration currently in effect, if any.
func (d *Decoder) Config() *ConfigFrame { return d.cfg }

// Buffered reports the number of undecoded bytes currently held.
func (d *Decoder) Buffered() int { return len(d.buf) }

// Offset reports the absolute stream offset of the next undecoded byte.
func (d *Decoder) Offset() uint64 { return d.base }

// Reset drops all buffered state (but keeps options and config).
func (d *Decoder) Reset() {
	d.buf = nil
	d.base = 0
	d.waste = 0
	d.garbagePending = false
	d.garbageStart = 0
	d.garbageLen = 0
}

// Write appends stream bytes. It returns ErrBufferFull, consuming nothing,
// when the bytes would exceed the configured buffer limit; drain frames
// with Next and retry. A single Write may not exceed the limit.
func (d *Decoder) Write(p []byte) (int, error) {
	if len(p) == 0 {
		return 0, nil
	}
	if len(d.buf)+len(p) > d.maxBuf {
		return 0, ErrBufferFull
	}
	if len(d.buf)+len(p) > cap(d.buf) {
		nb := make([]byte, len(d.buf), len(d.buf)+len(p))
		copy(nb, d.buf)
		d.buf = nb
		d.waste = 0
	}
	d.buf = append(d.buf, p...)
	return len(p), nil
}

// Next returns the next decoded frame, a *RejectError describing discarded
// bytes, or ErrNeedMoreData when the buffer holds no complete frame.
func (d *Decoder) Next() (Frame, error) {
	for {
		if len(d.buf) == 0 {
			return nil, ErrNeedMoreData
		}
		i := bytes.IndexByte(d.buf, syncByte)
		switch {
		case i < 0:
			d.addGarbage(len(d.buf))
			continue
		case i > 0:
			d.addGarbage(i)
			continue
		}
		// A sync candidate is at the buffer head; flush any pending
		// garbage run first so rejections stay in stream order.
		if d.garbagePending {
			r := &RejectError{
				Offset: d.garbageStart,
				Length: d.garbageLen,
				Reason: ReasonGarbage,
			}
			d.garbagePending = false
			return nil, r
		}
		if len(d.buf) < 2 {
			return nil, ErrNeedMoreData
		}
		ft, ver, ok := parseSync(d.buf[1])
		if !ok {
			r := &RejectError{Offset: d.base, Length: 1, Reason: ReasonBadSync,
				Detail: "bad frame type, version, or reserved bit"}
			d.discard(1)
			return nil, r
		}
		if len(d.buf) < 4 {
			return nil, ErrNeedMoreData
		}
		size := int(binary.BigEndian.Uint16(d.buf[2:4]))
		if size < minFrameSize || size > d.maxFrame {
			r := &RejectError{Offset: d.base, Length: 1, Reason: ReasonBadSize,
				Detail: "declared frame size out of bounds"}
			d.discard(1)
			return nil, r
		}
		if len(d.buf) < size {
			return nil, ErrNeedMoreData
		}
		raw := d.buf[:size]
		if crcCCITT(raw[:size-chkSize]) != binary.BigEndian.Uint16(raw[size-chkSize:]) {
			r := &RejectError{Offset: d.base, Length: 1, Reason: ReasonBadCRC}
			d.discard(1)
			return nil, r
		}
		f, err := parseFrame(ft, ver, raw, d.cfg)
		if err != nil {
			r := &RejectError{Offset: d.base, Length: uint64(size), Reason: ReasonBadPayload,
				Detail: err.Error()}
			d.discard(size)
			return nil, r
		}
		d.discard(size)
		if cfg, ok := f.(*ConfigFrame); ok {
			d.cfg = cfg
		}
		return f, nil
	}
}

// Close flushes trailing state at end of stream: pending garbage and any
// incomplete frame candidate are reported as a final *RejectError. It
// returns nil when the stream ended on a frame boundary.
func (d *Decoder) Close() error {
	if d.garbagePending {
		r := &RejectError{
			Offset: d.garbageStart,
			Length: d.garbageLen,
			Reason: ReasonGarbage,
		}
		d.garbagePending = false
		return r
	}
	if len(d.buf) > 0 {
		r := &RejectError{
			Offset: d.base,
			Length: uint64(len(d.buf)),
			Reason: ReasonTruncated,
		}
		d.discard(len(d.buf))
		return r
	}
	return nil
}

// addGarbage records n leading bytes as non-frame bytes and drops them.
// Consecutive runs are coalesced so the reported rejection is independent
// of input chunking.
func (d *Decoder) addGarbage(n int) {
	if !d.garbagePending {
		d.garbagePending = true
		d.garbageStart = d.base
		d.garbageLen = 0
	}
	d.garbageLen += uint64(n)
	d.discard(n)
}

func (d *Decoder) discard(n int) {
	d.base += uint64(n)
	d.buf = d.buf[n:]
	d.waste += n
	if d.waste >= 1<<16 && d.waste >= len(d.buf) {
		nb := make([]byte, len(d.buf))
		copy(nb, d.buf)
		d.buf = nb
		d.waste = 0
	}
}
