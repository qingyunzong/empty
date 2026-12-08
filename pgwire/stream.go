package pgwire

func be32(p []byte) int {
	return int(uint32(p[0])<<24 | uint32(p[1])<<16 | uint32(p[2])<<8 | uint32(p[3]))
}

// Stream is a zero-allocation, cursor-based incremental frame parser. It is
// the performance-oriented counterpart to Decoder: every Scan moves a
// cursor over the internal buffer and returns a frame that aliases it, so a
// hot loop performs no per-frame heap allocations.
//
// Typical use:
//
//	var s pgwire.Stream
//	s.Phase = pgwire.PhaseNormal
//	for {
//	    if _, err := s.Write(chunk); err != nil { // hard error
//	        s.Reset()
//	    }
//	    for s.Scan() {
//	        if err := s.Err(); err != nil { // recoverable oversize
//	            continue
//	        }
//	        frame := s.Frame()
//	        _ = frame
//	    }
//	    if s.NeedMore() {
//	        chunk = readMore()
//	    }
//	}
//
// A Stream is not safe for concurrent use.
type Stream struct {
	// Phase selects startup vs. labelled framing.
	Phase Phase
	// MaxFrameSize bounds tag+length+payload. Zero means the default.
	MaxFrameSize int
	// TrackCopy enables Copy sub-protocol state and EOF checks.
	TrackCopy bool

	buf      []byte
	pos      int
	owned    bool
	hardErr  error
	draining int
	inCopy   bool

	cur        Frame
	pendingErr error

	FramesDecoded  uint64
	BytesConsumed  uint64
	OversizeFrames uint64
	HardErrors     uint64
}

// Reset clears all buffered and error state, retaining configuration and
// allocated capacity.
func (s *Stream) Reset() {
	s.buf = s.buf[:0]
	s.pos = 0
	s.owned = false
	s.hardErr = nil
	s.draining = 0
	s.inCopy = false
	s.cur = Frame{}
	s.pendingErr = nil
}

func (s *Stream) maxFrame() int {
	switch {
	case s.MaxFrameSize == 0:
		return DefaultMaxFrameSize
	case s.MaxFrameSize < minFrameCap:
		return minFrameCap
	default:
		return s.MaxFrameSize
	}
}

// InCopy reports whether a Copy sub-protocol is open.
func (s *Stream) InCopy() bool { return s.inCopy }

// HardErr returns the unrecoverable error, or nil.
func (s *Stream) HardErr() error { return s.hardErr }

// NeedMore reports whether the parser is waiting for additional bytes.
func (s *Stream) NeedMore() bool {
	return s.hardErr == nil && s.pendingErr == nil && s.pos >= len(s.buf)
}

// Write appends a chunk. A hard error (ErrBadLength) is returned directly;
// recoverable oversize frames are surfaced through Err after Scan.
func (s *Stream) Write(chunk []byte) error {
	if s.hardErr != nil {
		return s.hardErr
	}
	if len(chunk) == 0 {
		return nil
	}

	// Fast path: nothing retained, alias the caller chunk directly.
	if len(s.buf) == 0 && s.pos == 0 {
		s.buf = chunk
		s.pos = 0
		s.owned = false
		return nil
	}

	// Detach from a caller-owned buffer before appending; otherwise compact
	// the owned buffer in place, keeping the retained region bounded.
	tail := s.buf[s.pos:]
	if !s.owned {
		cp := make([]byte, 0, len(tail)+len(chunk))
		cp = append(cp, tail...)
		cp = append(cp, chunk...)
		s.buf = cp
		s.owned = true
		s.pos = 0
		return nil
	}
	n := copy(s.buf, tail) // copy handles the overlapping regions safely
	s.buf = s.buf[:n]
	s.pos = 0
	s.buf = append(s.buf, chunk...)
	return nil
}

// Scan moves to the next available frame. It returns false when more data
// is needed, a hard error is active, or the buffered bytes are exhausted.
func (s *Stream) Scan() bool {
	if s.hardErr != nil {
		return false
	}
	s.pendingErr = nil
	p := s.buf[s.pos:]

	for len(p) > 0 {
		if s.draining > 0 {
			if len(p) < s.draining {
				s.draining -= len(p)
				s.BytesConsumed += uint64(len(p))
				s.pos += len(p)
				return false
			}
			s.BytesConsumed += uint64(s.draining)
			s.pos += s.draining
			p = p[s.draining:]
			s.draining = 0
			if len(p) == 0 {
				return false
			}
		}

		if s.Phase == PhaseStartup {
			if p[0] != 0 {
				s.cur = Frame{Tag: TagStartup, Kind: KindNegotiation, Payload: p[:1]}
				s.BytesConsumed++
				s.pos++
				return true
			}
			if len(p) < 4 {
				return false
			}
			length := be32(p)
			if length < 8 || length > maxInt32 {
				s.fail(join(ErrBadLength, "startup length %d invalid", length))
				return false
			}
			if length > s.maxFrame() {
				s.OversizeFrames++
				s.draining = length
				s.pendingErr = join(ErrFrameTooLarge, "startup frame %d > %d", length, s.maxFrame())
				s.cur = Frame{}
				return true
			}
			if len(p) < length {
				return false
			}
			s.cur = Frame{Tag: TagStartup, Kind: KindStartup, Payload: p[4:length]}
			s.BytesConsumed += uint64(length)
			s.FramesDecoded++
			s.pos += length
			return true
		}

		if len(p) < 5 {
			return false
		}
		length := be32(p[1:])
		if length < 4 || length > maxInt32 {
			s.fail(join(ErrBadLength, "labelled length %d invalid", length))
			return false
		}
		total := 1 + length
		if total > s.maxFrame() {
			s.OversizeFrames++
			s.draining = total
			s.pendingErr = join(ErrFrameTooLarge, "frame %c total %d > %d", p[0], total, s.maxFrame())
			s.cur = Frame{}
			return true
		}
		if len(p) < total {
			return false
		}
		tag := Tag(p[0])
		s.track(tag)
		s.cur = Frame{Tag: tag, Kind: KindLabeled, Payload: p[5:total]}
		s.BytesConsumed += uint64(total)
		s.FramesDecoded++
		s.pos += total
		return true
	}
	return false
}

// Frame returns the current frame. The payload aliases internal storage and
// is valid only until the next Scan, Write or Reset call.
func (s *Stream) Frame() Frame { return s.cur }

// Err returns a recoverable framing error (currently only
// ErrFrameTooLarge) associated with the current Scan, or nil. The parser
// automatically drains the offending bytes and keeps working.
func (s *Stream) Err() error {
	if s.pendingErr != nil {
		return s.pendingErr
	}
	return s.hardErr
}

// InputEOF reports an abnormal end of stream: a truncated frame, an
// unfinished drain, or a Copy sub-protocol lacking CopyDone.
func (s *Stream) InputEOF() error {
	if s.hardErr != nil {
		return s.hardErr
	}
	if s.draining > 0 || s.pos < len(s.buf) {
		return ErrTruncated
	}
	if s.TrackCopy && s.inCopy {
		return ErrCopyAborted
	}
	return nil
}

func (s *Stream) track(tag Tag) {
	if !s.TrackCopy {
		return
	}
	switch tag {
	case TagCopyInResponse, TagCopyOutResponse, TagCopyBothResponse:
		s.inCopy = true
	case TagCopyDone, TagCopyFail, TagReadyForQuery, TagErrorResponse:
		s.inCopy = false
	}
}

func (s *Stream) fail(err error) {
	s.hardErr = err
	s.HardErrors++
	s.buf = s.buf[:0]
	s.pos = 0
	s.owned = false
	s.draining = 0
}
