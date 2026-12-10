package natswire

// Decoder is a streaming, single-goroutine NATS line protocol parser.
//
// The retained bytes live in d.buf[d.start:]. Feed appends new bytes,
// drain advances d.start over complete frames, and compact slides the
// incomplete tail to the front before the next append. Message byte
// slices alias d.buf and therefore stay valid until the next Feed or
// Reset; callers that need to retain a frame use Message.Clone.
//
// Because payload interiors are skipped by declared length rather than
// scanned for newlines, every chunking of the same byte stream yields the
// same frame sequence and rejection point. A Decoder is not safe for
// concurrent use; give every connection its own instance.
type Decoder struct {
	cfg      Config
	buf      []byte
	start    int
	consumed int64
	failed   bool
	stored   *ProtocolError
}

// NewDecoder builds a Decoder with the given limits. A zero Config selects
// DefaultConfig; invalid limits return an error.
func NewDecoder(cfg Config) (*Decoder, error) {
	if err := cfg.normalize(); err != nil {
		return nil, err
	}
	return &Decoder{cfg: cfg}, nil
}

// Reset returns the Decoder to its initial state, releasing retained input
// and clearing any fatal error and stream offset.
func (d *Decoder) Reset() {
	d.buf = nil
	d.start = 0
	d.consumed = 0
	d.failed = false
	d.stored = nil
}

// Offset is the number of stream bytes already consumed, including bytes
// belonging to frames emitted earlier. The Offset recorded on a
// ProtocolError points at the first byte of the rejected frame.
func (d *Decoder) Offset() int64 { return d.consumed }

// Buffered reports how many not-yet-consumed bytes are retained.
func (d *Decoder) Buffered() int { return len(d.buf) - d.start }

func (d *Decoder) storedError() error { return d.stored }

func (d *Decoder) fail(op Op, kind ErrorKind, detail string) *ProtocolError {
	pe := &ProtocolError{
		Kind:   kind,
		Op:     op,
		Offset: d.consumed,
		base:   kindBaseError(kind),
		detail: detail,
	}
	d.failed = true
	d.stored = pe
	return pe
}

// Feed appends chunk to the connection buffer and emits every frame that
// becomes complete. Ingestion is bounded by MaxBuffer regardless of the
// caller's chunk size: complete frames are drained before more bytes are
// accepted, and an incomplete frame that fills the buffer is rejected.
//
// On a protocol violation parsing stops permanently; the returned
// *ProtocolError carries the absolute stream offset of the bad frame.
// Later Feed calls return the same error until Reset is called.
func (d *Decoder) Feed(chunk []byte, emit func(*Message)) error {
	if emit == nil {
		return &ProtocolError{Kind: KindMalformed, base: ErrMalformed,
			detail: "nil emit callback", Offset: d.consumed}
	}
	if d.failed {
		return d.storedError()
	}
	for len(chunk) > 0 {
		// Slide the incomplete tail to the front so the whole capacity
		// beyond it can receive the next bounded piece.
		if d.start > 0 {
			d.compact()
		}
		room := d.cfg.MaxBuffer - len(d.buf)
		if room <= 0 {
			return d.fail(OpUnknown, KindBufferLimit, "incomplete frame fills buffer")
		}
		n := len(chunk)
		if n > room {
			n = room
		}
		d.buf = append(d.buf, chunk[:n]...)
		chunk = chunk[n:]

		if err := d.drain(emit); err != nil {
			return err
		}
	}
	return nil
}

// compact moves the unconsumed tail to the front. It must only run between
// Feed iterations, after the previous drain returned and before more bytes
// are appended, so no emitted frame is read afterwards.
func (d *Decoder) compact() {
	if d.start == 0 {
		return
	}
	if d.start == len(d.buf) {
		// Release oversized backing arrays; reuse small ones.
		if cap(d.buf) > d.cfg.MaxBuffer {
			d.buf = nil
		} else {
			d.buf = d.buf[:0]
		}
	} else {
		tail := d.buf[d.start:]
		remaining := copy(d.buf, tail)
		d.buf = d.buf[:remaining]
	}
	d.start = 0
}

// drain advances d.start over every complete frame in d.buf. Payload
// interiors are skipped by declared length, never scanned for newlines.
// A return with d.start < len(d.buf) means the tail is an incomplete
// frame awaiting more bytes.
func (d *Decoder) drain(emit func(*Message)) error {
	for d.start < len(d.buf) {
		view := d.buf[d.start:]
		lineIdx := indexCRLF(view)
		if lineIdx < 0 {
			if len(view) >= d.cfg.MaxControlLine {
				return d.fail(OpUnknown, KindControlLineTooLong,
					"unterminated control line exceeds limit")
			}
			return nil
		}
		line := view[:lineIdx]
		if lineIdx+2 > d.cfg.MaxControlLine {
			return d.fail(OpUnknown, KindControlLineTooLong,
				"control line exceeds limit")
		}

		msg, op, bodyNeed, kind, perr := d.parseControlLine(line)
		if perr != nil {
			return d.fail(op, kind, perr.Error())
		}

		// bodyStart is the first byte after the control-line CRLF.
		bodyStart := d.start + lineIdx + 2
		var nextStart int
		if hasBody(op) {
			// Delivery frames always carry a payload (possibly empty)
			// followed by a dedicated CRLF, even when the declared length
			// is zero.
			payloadEnd := bodyStart + bodyNeed
			if payloadEnd+2 > len(d.buf) {
				return nil
			}
			if d.buf[payloadEnd] != '\r' || d.buf[payloadEnd+1] != '\n' {
				return d.fail(op, KindMissingCRLF,
					"payload is not terminated by CRLF")
			}
			body := d.buf[bodyStart:payloadEnd]
			if fillErr := d.fillBody(msg, op, body); fillErr != nil {
				fillErr.Offset = d.consumed
				d.failed = true
				d.stored = fillErr
				return fillErr
			}
			nextStart = payloadEnd + 2
		} else {
			nextStart = bodyStart
		}

		emit(msg)
		frameBytes := nextStart - d.start
		d.start = nextStart
		d.consumed += int64(frameBytes)
	}
	return nil
}

// indexCRLF returns the index of the next CR LF pair in data, or -1.
func indexCRLF(data []byte) int {
	for i := 0; i+1 < len(data); i++ {
		if data[i] == '\r' && data[i+1] == '\n' {
			return i
		}
	}
	return -1
}

// hasBody reports whether an operation follows its control line with a
// length-delimited payload and a trailing CRLF.
func hasBody(op Op) bool {
	switch op {
	case OpPub, OpHPub, OpMsg, OpHMsg:
		return true
	default:
		return false
	}
}
