package trackscan

import (
	"encoding/binary"
	"errors"
)

// Container magic and header constants.
const (
	streamMagic  = "DSTS"
	streamHdrLen = 8
	trackHdrLen  = 8
	supportedVer = 1
)

type streamPhase int

const (
	phaseHeader streamPhase = iota
	phaseTrackHeader
	phaseTrackPayload
	phaseFinished
)

// StreamScanner incrementally parses the outer DSTS container and every
// contained track from arbitrarily sized fragments. As with Scanner, each
// instance is single-goroutine; share only thread-safe Interceptors.
type StreamScanner struct {
	rec        *Recorder
	maxBuffer  int
	buf        []byte
	phase      streamPhase
	version    uint16
	trackCount uint16
	tracksSeen uint16
	curTrack   uint32
	curLen     int
	curFed     int
	curScan    *Scanner
}

// NewStreamScanner creates a container-level scanner. Events and violations
// from inner tracks are merged into its built-in Recorder (and forwarded to
// the optional interceptor).
func NewStreamScanner() *StreamScanner {
	s := &StreamScanner{
		rec:       NewRecorder(false),
		phase:     phaseHeader,
		maxBuffer: DefaultMaxBuffer,
	}
	return s
}

// Reset restores the scanner to its initial state, reusing capacity.
func (s *StreamScanner) Reset() {
	s.buf = s.buf[:0]
	s.phase = phaseHeader
	s.version = 0
	s.trackCount = 0
	s.tracksSeen = 0
	s.curTrack = 0
	s.curLen = 0
	s.curFed = 0
	s.curScan = nil
	s.rec.Reset()
}

// Events returns all events emitted by every track so far.
func (s *StreamScanner) Events() []Event { return s.rec.Events() }

// Violations returns all container and track violations so far.
func (s *StreamScanner) Violations() []Violation { return s.rec.Violations() }

// Feed consumes one container fragment. It returns ErrDone after the full
// declared set of tracks has been processed.
func (s *StreamScanner) Feed(fragment []byte) (err error) {
	defer func() {
		if r := recover(); r != nil {
			s.emitViolation(Violation{
				Code:    CodeInternal,
				Offset:  len(s.buf),
				Message: errString(r),
			})
			s.phase = phaseFinished
			err = errors.New("trackscan: internal recovery in container scanner")
		}
	}()

	if s.phase == phaseFinished {
		// Bytes arriving after completion are framing violations, not data.
		if len(fragment) > 0 {
			s.emitViolation(Violation{
				Code:      CodeContainer,
				Declared:  len(fragment),
				Available: 0,
				Message:   "bytes received after stream completion",
			})
		}
		return ErrDone
	}
	if len(fragment) > 0 {
		if len(s.buf)+len(fragment) > s.maxBuffer {
			s.emitViolation(Violation{
				Code:      CodeBufferLimit,
				Offset:    len(s.buf),
				Declared:  len(s.buf) + len(fragment),
				Available: s.maxBuffer,
				Message:   "retained container fragment exceeds buffer limit",
			})
			s.phase = phaseFinished
			return errors.New("trackscan: container fragment exceeds buffer limit")
		}
		s.buf = append(s.buf, fragment...)
	}

	for {
		switch s.phase {
		case phaseHeader:
			if len(s.buf) < streamHdrLen {
				return s.tailCheck(fragment)
			}
			if string(s.buf[:4]) != streamMagic {
				s.emitViolation(Violation{
					Code:    CodeContainer,
					Offset:  0,
					Byte:    s.buf[0],
					Message: "bad container magic; expected DSTS",
				})
				s.phase = phaseFinished
				return errors.New("trackscan: bad container magic")
			}
			s.version = binary.BigEndian.Uint16(s.buf[4:6])
			s.trackCount = binary.BigEndian.Uint16(s.buf[6:8])
			if s.version != supportedVer {
				s.emitViolation(Violation{
					Code:     CodeContainer,
					Offset:   4,
					Declared: int(s.version),
					Message:  "unsupported container version",
				})
				s.phase = phaseFinished
				return errors.New("trackscan: unsupported container version")
			}
			s.buf = compact(s.buf, streamHdrLen)
			if s.trackCount == 0 {
				s.phase = phaseFinished
				return ErrDone
			}
			s.phase = phaseTrackHeader
		case phaseTrackHeader:
			if len(s.buf) < trackHdrLen {
				return s.tailCheck(fragment)
			}
			s.curTrack = binary.BigEndian.Uint32(s.buf[0:4])
			s.curLen = int(binary.BigEndian.Uint32(s.buf[4:8]))
			s.buf = compact(s.buf, trackHdrLen)
			s.curFed = 0
			s.curScan = NewScanner(s.curTrack, s.curLen, WithInterceptor(s))
			s.tracksSeen++
			s.phase = phaseTrackPayload
		case phaseTrackPayload:
			// A fragment boundary can leave bytes that actually belong to the
			// next track header when curLen was already fully fed.
			if s.curFed >= s.curLen {
				s.phase = phaseTrackHeader
				continue
			}
			remaining := s.curLen - s.curFed
			n := remaining
			if n > len(s.buf) {
				n = len(s.buf)
			}
			if n > 0 {
				if feedErr := s.curScan.Feed(s.buf[:n]); feedErr != nil && !errors.Is(feedErr, ErrDone) {
					return feedErr
				}
				s.curFed += n
				s.buf = compact(s.buf, n)
			}
			if s.curFed < s.curLen {
				return s.tailCheck(fragment)
			}
			// Flush end-of-input semantics for a track whose payload ended
			// without an end-of-track marker.
			if flushErr := s.curScan.Feed(nil); flushErr != nil && !errors.Is(flushErr, ErrDone) {
				return flushErr
			}
			s.curScan = nil
			if int(s.tracksSeen) >= int(s.trackCount) {
				if len(s.buf) > 0 {
					s.emitViolation(Violation{
						Code:      CodeContainer,
						Offset:    0,
						Declared:  len(s.buf),
						Available: 0,
						Message:   "trailing bytes after declared track set",
					})
					s.buf = s.buf[:0]
				}
				s.phase = phaseFinished
			} else {
				s.phase = phaseTrackHeader
			}
		case phaseFinished:
			return ErrDone
		}
	}
}

// tailCheck reports truncation when the caller signalled end of input while
// framing bytes are still pending.
func (s *StreamScanner) tailCheck(fragment []byte) error {
	// An empty fragment is only an end-of-input signal for framing phases
	// (header / track header) or once every declared track has started.
	// Mid-payload empties are routine flushes for the inner track scanner.
	if len(fragment) == 0 && len(s.buf) > 0 && s.phase != phaseFinished &&
		(s.phase != phaseTrackPayload || int(s.tracksSeen) >= int(s.trackCount)) {
		s.emitViolation(Violation{
			Code:      CodeTruncatedInput,
			TrackID:   s.curTrack,
			Offset:    0,
			Declared:  len(s.buf),
			Available: 0,
			Message:   "container ended in the middle of framing or track data",
		})
		s.phase = phaseFinished
		return ErrDone
	}
	return nil
}

// OnEvent forwards inner-track events into the container recorder.
func (s *StreamScanner) OnEvent(ev Event) { s.emitEvent(ev) }

// OnViolation forwards inner-track violations into the container recorder.
func (s *StreamScanner) OnViolation(v Violation) { s.emitViolation(v) }

func (s *StreamScanner) emitEvent(ev Event) {
	s.rec.OnEvent(ev)
}

func (s *StreamScanner) emitViolation(v Violation) {
	s.rec.OnViolation(v)
}

// Parse decodes a complete container in one call, returning every event and
// every violation without retaining parser state.
func Parse(stream []byte) ([]Event, []Violation) {
	s := NewStreamScanner()
	_ = s.Feed(stream)
	return s.Events(), s.Violations()
}

// ScanTrack decodes a single standalone track payload of known physical
// length (pass 0 for unbounded).
func ScanTrack(trackID uint32, physicalLen int, payload []byte, options ...Option) ([]Event, []Violation) {
	s := NewScanner(trackID, physicalLen, options...)
	_ = s.Feed(payload)
	_ = s.Feed(nil)
	return s.Events(), s.Violations()
}

// errString renders a recovered value without importing fmt in this file.
func errString(r any) string {
	if e, ok := r.(error); ok {
		return "defensive recovery from panic: " + e.Error()
	}
	return "defensive recovery from panic"
}
