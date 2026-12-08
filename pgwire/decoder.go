package pgwire

// Decoder is an incremental frame parser with a queued, frame-at-a-time
// API. It wraps Stream and buffers every complete frame produced by a Write
// so callers can pull them with Next at their own pace. For allocation-free
// hot paths use Stream directly.
//
// The zero value is ready in PhaseStartup with DefaultMaxFrameSize. A
// Decoder is not safe for concurrent use.
type Decoder struct {
	// Phase selects startup vs. labelled framing.
	Phase Phase
	// MaxFrameSize bounds tag+length+payload for a single frame. Zero means
	// DefaultMaxFrameSize; values under 8 are clamped.
	MaxFrameSize int
	// TrackCopy makes the decoder follow Copy response framing and surface
	// ErrCopyAborted through InputEOF.
	TrackCopy bool

	s     Stream
	queue []queuedFrame
	head  int
}

type queuedFrame struct {
	frame Frame
	err   error
}

func (d *Decoder) stream() *Stream {
	d.s.Phase = d.Phase
	d.s.MaxFrameSize = d.MaxFrameSize
	d.s.TrackCopy = d.TrackCopy
	return &d.s
}

// Reset clears all buffered bytes, queued frames, copy and error state while
// retaining configuration and allocated capacity.
func (d *Decoder) Reset() {
	d.stream().Reset()
	d.queue = d.queue[:0]
	d.head = 0
}

// InCopy reports whether a Copy sub-protocol is currently open.
func (d *Decoder) InCopy() bool { return d.stream().InCopy() }

// HardErr returns the current unrecoverable error, or nil.
func (d *Decoder) HardErr() error { return d.stream().HardErr() }

// Write appends a chunk and parses every complete frame it contains.
// Frames are retrieved with Next; a partial tail is retained.
//
// Write never panics on malformed input. Recoverable framing errors
// (ErrFrameTooLarge) are delivered through Next and parsing resumes once
// the offending bytes are drained; unrecoverable errors (ErrBadLength) put
// the decoder in a hard-error state cleared by Reset.
func (d *Decoder) Write(chunk []byte) error {
	s := d.stream()
	if err := s.Write(chunk); err != nil {
		return err
	}
	// Recycle the queue once all previously produced frames are consumed.
	if d.head == len(d.queue) {
		d.queue = d.queue[:0]
		d.head = 0
	}
	for s.Scan() {
		if err := s.Err(); err != nil {
			d.queue = append(d.queue, queuedFrame{err: err})
			continue
		}
		f := s.Frame()
		// Defensive copy: the Stream may reuse its backing storage on a
		// later Write while queued frames are still outstanding.
		cp := make([]byte, len(f.Payload))
		copy(cp, f.Payload)
		f.Payload = cp
		d.queue = append(d.queue, queuedFrame{frame: f})
	}
	// Surface a hard error to the Write caller as well.
	return s.HardErr()
}

// Next returns the next decoded frame. ErrNeedMoreData is returned when no
// complete frame is currently buffered; a hard error is returned until
// Reset is called. Recoverable framing errors are returned once, with a
// zero Frame, after which decoding continues.
func (d *Decoder) Next() (Frame, error) {
	s := d.stream()
	if hard := s.HardErr(); hard != nil {
		return Frame{}, hard
	}
	if d.head >= len(d.queue) {
		return Frame{}, ErrNeedMoreData
	}
	item := d.queue[d.head]
	d.head++
	if item.err != nil {
		return Frame{}, item.err
	}
	return item.frame, nil
}

// InputEOF signals that no more stream bytes will arrive. It returns
// ErrTruncated if part of a frame is still buffered, ErrCopyAborted if a
// Copy sub-protocol never received CopyDone, otherwise nil.
func (d *Decoder) InputEOF() error {
	return d.stream().InputEOF()
}

// Stats mirrors the counters of the underlying Stream.
func (d *Decoder) Stats() (frames, bytes, oversize, hardErrors uint64) {
	s := d.stream()
	return s.FramesDecoded, s.BytesConsumed, s.OversizeFrames, s.HardErrors
}
