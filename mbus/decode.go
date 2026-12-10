package mbus

// Decoder is a streaming M-Bus frame decoder. A Decoder is not safe for
// concurrent use; give each producer goroutine its own Decoder (see the
// race-checked tests for the concurrent pattern).
type Decoder struct {
	onFrame func(*Frame)
	onError func(*FrameError)

	state state
	acc   byte // running eight-bit checksum
	l1    byte // first length byte
	l2    byte // second length byte
	idx   int  // bytes consumed inside the current frame
	need  int  // total payload bytes (L) for a long frame

	buf     [wireBufSize]byte
	records [MaxRecords]Record
	frame   Frame

	// pending holds one byte that must be re-processed after a resync.
	pend    byte
	pending bool

	parseRecords bool

	bytes  int64
	frames int64
	errs   int64
	resync int64
}

type state uint8

const (
	stIdle state = iota
	stShortC
	stShortA
	stShortCS
	stShortStop
	stLongL1
	stLongL2
	stLongStart2
	stLongPayload
	stLongCS
	stLongStop
)

// Option configures a Decoder at construction.
type Option func(*Decoder)

// WithFrameHandler installs the callback invoked for every well-formed frame.
// Frame storage is reused between callbacks and must be cloned if retained.
func WithFrameHandler(fn func(*Frame)) Option {
	return func(d *Decoder) { d.onFrame = fn }
}

// WithErrorHandler installs the callback invoked for every structural or
// checksum violation.
func WithErrorHandler(fn func(*FrameError)) Option {
	return func(d *Decoder) { d.onError = fn }
}

// WithRecordParsing enables bounded DIF/VIF record parsing for every decoded
// long frame. Parsing failures are attached to the frame via
// Frame.RecordParseError instead of aborting the stream.
func WithRecordParsing() Option {
	return func(d *Decoder) { d.parseRecords = true }
}

// NewDecoder creates a Decoder with bounded, preallocated working memory.
func NewDecoder(opts ...Option) *Decoder {
	d := &Decoder{}
	for _, opt := range opts {
		opt(d)
	}
	return d
}

// Reset returns the decoder to its initial state without changing the
// configured callbacks or releasing the preallocated buffers.
func (d *Decoder) Reset() {
	d.state = stIdle
	d.acc, d.l1, d.l2 = 0, 0, 0
	d.idx, d.need = 0, 0
	d.pending = false
	d.bytes, d.frames, d.errs, d.resync = 0, 0, 0, 0
}

// Stats are cumulative decoder counters.
type Stats struct {
	Bytes   int64 // total bytes consumed
	Frames  int64 // well-formed frames delivered
	Errors  int64 // structural/checksum violations reported
	Resyncs int64 // times the decoder resynchronized the stream
}

// Stats returns a snapshot of the cumulative counters.
func (d *Decoder) Stats() Stats {
	return Stats{
		Bytes:   d.bytes,
		Frames:  d.frames,
		Errors:  d.errs,
		Resyncs: d.resync,
	}
}

// Write feeds a byte chunk into the decoder and implements io.Writer. Splitting
// a stream across any number of Write calls, including one byte per call,
// yields identical frames and errors in identical order.
func (d *Decoder) Write(p []byte) (int, error) {
	for _, b := range p {
		d.bytes++
		d.step(b)
	}
	return len(p), nil
}

// WriteByte feeds a single byte into the decoder.
func (d *Decoder) WriteByte(b byte) error {
	d.bytes++
	d.step(b)
	return nil
}

func (d *Decoder) step(b byte) {
	// A previously rejected byte is reprocessed as a potential frame start
	// before the new byte; the loop drains any chained resynchronizations
	// without dropping input.
	for {
		if d.pending {
			d.pending = false
			b, d.pend = d.pend, b
		}
		d.dispatch(b)
		if !d.pending {
			return
		}
	}
}

func (d *Decoder) dispatch(b byte) {
	switch d.state {
	case stIdle:
		switch b {
		case CharSingle:
			d.emitControl()
		case CharStartShort:
			d.state = stShortC
		case CharStartLong:
			d.state = stLongL1
		default:
			d.resync++
		}

	case stShortC:
		d.buf[0] = b
		d.acc = b
		d.state = stShortA
	case stShortA:
		d.buf[1] = b
		d.acc += b
		d.state = stShortCS
	case stShortCS:
		d.buf[2] = b
		if b != d.acc {
			d.fail(ErrChecksum, b)
			return
		}
		d.state = stShortStop
	case stShortStop:
		if b != CharStop {
			d.fail(ErrStop, b)
			return
		}
		d.emitShort()

	case stLongL1:
		d.l1 = b
		d.state = stLongL2
	case stLongL2:
		d.l2 = b
		if d.l1 != d.l2 {
			d.fail(ErrLengthMismatch, b)
			return
		}
		if d.l1 < MinLongPayload || d.l1 > MaxLongPayload {
			d.fail(ErrLengthRange, b)
			return
		}
		d.need = int(d.l1)
		d.state = stLongStart2
	case stLongStart2:
		if b != CharStartLong {
			d.fail(ErrSecondStart, b)
			return
		}
		d.acc = 0
		d.idx = 0
		d.state = stLongPayload
	case stLongPayload:
		d.buf[d.idx] = b
		d.acc += b
		d.idx++
		if d.idx == d.need {
			d.state = stLongCS
		}
	case stLongCS:
		d.buf[d.idx] = b
		if b != d.acc {
			d.fail(ErrChecksum, b)
			return
		}
		d.state = stLongStop
	case stLongStop:
		if b != CharStop {
			d.fail(ErrStop, b)
			return
		}
		d.emitLong()
	}
}

// fail reports a violation, returns to idle and arranges for the offending
// byte (already counted) to be interpreted as a potential new frame start.
func (d *Decoder) fail(err error, b byte) {
	d.errs++
	if d.onError != nil {
		d.onError(&FrameError{Offset: d.bytes - 1, Err: err})
	}
	d.state = stIdle
	d.resync++
	d.pend = b
	d.pending = true
}

func (d *Decoder) emitControl() {
	d.frame.typ = FrameControl
	d.frame.length = 0
	d.frame.raw = d.buf[:1]
	d.frame.raw[0] = CharSingle
	d.frame.payload = nil
	d.frame.payloadOff = 0
	d.frame.records = nil
	d.frame.recordsParsed = false
	d.frame.recordErr = nil
	d.frames++
	if d.onFrame != nil {
		d.onFrame(&d.frame)
	}
}

func (d *Decoder) emitShort() {
	// buf layout: C A CS; wire layout: 10 C A CS 16.
	d.buf[4] = CharStop
	d.buf[3] = d.buf[2] // checksum
	d.buf[2] = d.buf[1] // A
	d.buf[1] = d.buf[0] // C
	d.buf[0] = CharStartShort

	d.frame.typ = FrameShort
	d.frame.length = 0
	d.frame.raw = d.buf[:5]
	d.frame.payloadOff = 1
	d.frame.payload = d.buf[1:3]
	d.frame.records = nil
	d.frame.recordsParsed = false
	d.frame.recordErr = nil
	d.frames++
	if d.onFrame != nil {
		d.onFrame(&d.frame)
	}
	d.state = stIdle
}

func (d *Decoder) emitLong() {
	payloadEnd := d.need
	// Assemble the full wire frame: 68 L L 68 payload CS 16.
	rawStart := MaxLongPayload + 1 // strictly above the input region [0, L)
	off := 0
	d.buf[rawStart+off] = CharStartLong
	off++
	d.buf[rawStart+off] = d.l1
	off++
	d.buf[rawStart+off] = d.l1
	off++
	d.buf[rawStart+off] = CharStartLong
	off++
	copy(d.buf[rawStart+off:], d.buf[:payloadEnd]) // disjoint payload region
	off += payloadEnd
	d.buf[rawStart+off] = d.acc // checksum
	off++
	d.buf[rawStart+off] = CharStop

	rawLen := 4 + d.need + 2
	f := &d.frame
	f.typ = FrameLong
	f.length = d.need
	f.raw = d.buf[rawStart : rawStart+rawLen]
	f.payloadOff = 4
	f.payload = d.buf[rawStart+4 : rawStart+4+payloadEnd]
	f.recordsParsed = false
	f.recordErr = nil
	f.records = nil
	if d.parseRecords {
		f.records, f.recordErr = parseRecords(f.payload, d.records[:0])
		f.recordsParsed = true
	}
	d.frames++
	if d.onFrame != nil {
		d.onFrame(f)
	}
	d.state = stIdle
}
