package trackscan

import "fmt"

// scanState is the state machine phase of a single-track Scanner.
type scanState int

const (
	scanDelta scanState = iota // expecting a delta-time VLQ
	scanEvent                  // expecting an event status or running data
	scanDone                   // end-of-track consumed or terminal failure
)

// Event is one fully validated track event. Data is an owned copy and may
// be retained by the caller after subsequent feeds. For implicit running
// status events (no status byte on the wire), Offset points at the first
// data byte instead of a status byte.
type Event struct {
	TrackID  uint32
	Offset   int
	Delta    int
	Status   byte   // effective status, including implicit running status
	MetaType byte   // meta event type (only meaningful when Status == 0xFF)
	Data     []byte // channel data bytes or extended payload (owned)
}

// IsMeta reports whether the event is a meta event.
func (e Event) IsMeta() bool { return e.Status == 0xFF }

// IsSysex reports whether the event is an extended sysex event.
func (e Event) IsSysex() bool { return e.Status == 0xF0 || e.Status == 0xF7 }

// IsEndOfTrack reports whether the event is the end-of-track marker.
func (e Event) IsEndOfTrack() bool {
	return e.Status == 0xFF && e.MetaType == 0x2F && len(e.Data) == 0
}

// Scanner incrementally parses one track payload from arbitrary fragments.
// A Scanner is not safe for concurrent use by itself; give each goroutine
// its own Scanner (or use ScannerPool) and share only thread-safe
// Interceptors. The type holds no package-global mutable state.
type Scanner struct {
	guard            Guard
	rec              *Recorder
	extra            Interceptor
	buf              []byte
	base             int // track-relative offset of buf[0]
	state            scanState
	running          byte // last established channel status, zero if none
	delta            int
	deltaStart       int // offset where the current delta-time began
	maxBuffer        int
	resyncing        bool // skipping bytes inside a realignment sweep
	trailingReported bool // EOT trailing-data violation already emitted
}

// NewScanner creates a Scanner for one track. physicalLen is the exact
// payload length declared by the container; pass 0 for an unbounded
// standalone parser.
func NewScanner(trackID uint32, physicalLen int, options ...Option) *Scanner {
	s := &Scanner{
		guard:     NewGuard(trackID, physicalLen),
		rec:       NewRecorder(false),
		state:     scanDelta,
		maxBuffer: DefaultMaxBuffer,
	}
	for _, opt := range options {
		opt(s)
	}
	return s
}

// Reset restores the scanner to its construction state, retaining the
// configuration (guard, interceptor, buffer limit) and reusing capacity.
func (s *Scanner) Reset() {
	s.buf = s.buf[:0]
	s.base = 0
	s.state = scanDelta
	s.running = 0
	s.delta = 0
	s.deltaStart = 0
	s.resyncing = false
	s.trailingReported = false
	s.rec.Reset()
}

// TrackID reports the guarded track identifier.
func (s *Scanner) TrackID() uint32 { return s.guard.TrackID() }

// Events returns the events emitted so far.
func (s *Scanner) Events() []Event { return s.rec.Events() }

// Violations returns the violations reported so far.
func (s *Scanner) Violations() []Violation { return s.rec.Violations() }

// Feed appends one fragment and drains every event that is fully available.
// Incomplete trailing bytes are retained for the next call. A nil or empty
// fragment acts as an end-of-input flush, reporting a truncation violation
// for any retained partial event. It returns ErrDone once an end-of-track
// marker has been consumed; further feeds are rejected. Malformed input
// never causes a panic and is surfaced through Violations instead.
func (s *Scanner) Feed(fragment []byte) (err error) {
	defer func() {
		if r := recover(); r != nil {
			s.emitViolation(Violation{
				Code:    CodeInternal,
				TrackID: s.guard.TrackID(),
				Offset:  s.base + len(s.buf),
				Message: fmt.Sprintf("defensive recovery from panic: %v", r),
			})
			s.state = scanDone
			err = fmt.Errorf("trackscan: internal recovery: %v", r)
		}
	}()

	if s.state == scanDone {
		if len(fragment) > 0 && len(s.buf) == 0 && !s.trailingReported {
			off := s.base
			declared := len(fragment)
			if s.guard.Bounded() {
				declared = s.guard.PhysicalLen() - off
			}
			s.emitViolation(s.guard.violation(CodeTrailingData, off, fragment[0],
				declared, s.guard.Remaining(off),
				"bytes follow end-of-track marker"))
			s.trailingReported = true
		}
		return ErrDone
	}
	if len(fragment) > 0 {
		if len(s.buf)+len(fragment) > s.maxBuffer {
			v := s.guard.violation(CodeBufferLimit, s.base+len(s.buf), 0,
				len(s.buf)+len(fragment), s.maxBuffer,
				"retained fragment exceeds configured buffer limit")
			s.emitViolation(v)
			s.state = scanDone
			return fmt.Errorf("trackscan: %w: %s", ErrDone, v.Message)
		}
		s.buf = append(s.buf, fragment...)
	}

	if err := s.drain(); err != nil {
		return err
	}
	if len(fragment) == 0 {
		s.reportTruncation()
		if s.state == scanDone {
			return ErrDone
		}
	}
	return nil
}

// drain consumes complete events from the retained buffer, compacting
// unconsumed prefix bytes after every state-machine step.
func (s *Scanner) drain() error {
	for len(s.buf) > 0 {
		if s.state == scanDone {
			return ErrDone
		}
		if s.state == scanDelta {
			res := s.guard.decodeVLQ(s.buf, s.base, 0)
			if res.viol != nil {
				s.emitViolation(*res.viol)
				s.running = 0
				s.resync(res.consumed)
				continue
			}
			if !res.done {
				return nil
			}
			s.delta = res.value
			s.deltaStart = s.base
			s.advance(res.consumed)
			s.state = scanEvent
			if len(s.buf) == 0 {
				return nil
			}
		}
		if s.state != scanEvent {
			return nil
		}

		status := s.buf[0]
		switch {
		case status >= 0x80 && status <= 0xEF:
			s.resyncing = false
			if done := s.handleChannel(status); !done {
				return nil
			}
		case status == 0xF0 || status == 0xF7:
			s.resyncing = false
			if done := s.handleExtended(status); !done {
				return nil
			}
		case status == 0xFF:
			s.resyncing = false
			if done := s.handleMeta(); !done {
				return nil
			}
		case status >= 0xF1 && status <= 0xFE:
			s.resyncing = false
			off := s.base
			s.emitViolation(s.guard.violation(CodeUnknownStatus, off, status, 0,
				s.guard.Remaining(off), "undefined system status byte"))
			s.running = 0
			s.resync(1)
		default:
			// High bit clear: implicit continuation via running status.
			if s.running == 0 {
				if s.resyncing {
					// Already reported by the violation that started this
					// realignment sweep; keep scanning silently.
					s.advance(1)
					continue
				}
				off := s.base
				s.emitViolation(s.guard.violation(CodeImplicitStatus, off, status, 0,
					s.guard.Remaining(off),
					"data byte without an established running status"))
				s.resync(1)
				continue
			}
			if done := s.handleChannel(s.running); !done {
				return nil
			}
		}
	}
	return nil
}

// handleChannel parses a channel message, either explicit (status present at
// buf[0]) or implicit via running status (buf[0] is the first data byte).
// It returns false when the retained fragment does not yet hold the whole
// event.
func (s *Scanner) handleChannel(status byte) bool {
	explicit := s.buf[0] == status
	dataLen := channelDataLen(status)
	if dataLen < 0 {
		off := s.base
		s.emitViolation(s.guard.violation(CodeUnknownStatus, off, status, 0,
			s.guard.Remaining(off), "status outside channel message range"))
		s.running = 0
		s.resync(1)
		return true
	}

	need := dataLen
	if explicit {
		need++
	}
	if len(s.buf) < need {
		return false
	}
	statusOff := s.base
	start := 0
	if explicit {
		start = 1
	}
	data, ok := s.guard.Slice(s.buf, start, dataLen)
	if !ok {
		off := s.base
		s.emitViolation(s.guard.violation(CodePayloadOverflow, off, status, need,
			s.guard.Remaining(off), "channel message crosses physical track end"))
		s.resync(len(s.buf))
		return true
	}
	payload := make([]byte, dataLen)
	copy(payload, data)
	s.emitEvent(Event{
		TrackID: s.guard.TrackID(),
		Offset:  statusOff,
		Delta:   s.delta,
		Status:  status,
		Data:    payload,
	})
	s.running = status
	s.advance(need)
	s.state = scanDelta
	return true
}

// handleExtended parses an 0xF0/0xF7 sysex event: VLQ payload length then
// payload. It returns false while awaiting more fragment bytes.
func (s *Scanner) handleExtended(status byte) bool {
	return s.parseExtended(status, false)
}

// handleMeta parses an 0xFF meta event: meta type, VLQ length, payload. The
// end-of-track marker terminates the scanner.
func (s *Scanner) handleMeta() bool {
	return s.parseExtended(0xFF, true)
}

// parseExtended implements the shared framing of sysex and meta events.
// When isMeta is true the byte after status is a meta-type byte.
func (s *Scanner) parseExtended(status byte, isMeta bool) bool {
	statusOff := s.base
	pos := 1
	var metaType byte
	if isMeta {
		if len(s.buf) < 2 {
			return false
		}
		metaType = s.buf[1]
		pos = 2
	}

	res := s.guard.decodeVLQ(s.buf[pos:], s.base+pos, 0)
	if res.viol != nil {
		s.emitViolation(*res.viol)
		s.running = 0
		s.resync(pos + res.consumed)
		return true
	}
	if !res.done {
		return false
	}
	length := res.value
	headerLen := pos + res.consumed
	total := headerLen + length
	if total < headerLen { // length overflowed int
		off := s.base + headerLen
		s.emitViolation(s.guard.violation(CodePayloadOverflow, off, status, length,
			s.guard.Remaining(statusOff), "declared length overflows address space"))
		s.running = 0
		s.resync(headerLen)
		return true
	}

	payloadTrackOff := s.base + headerLen
	if !s.guard.Fits(payloadTrackOff, length) {
		available := s.guard.Remaining(payloadTrackOff)
		s.emitViolation(s.guard.violation(CodePayloadOverflow, statusOff, status, length,
			available, fmt.Sprintf(
				"extended event payload declares %d byte(s) but only %d byte(s) remain before physical track end",
				length, available)))
		s.running = 0
		s.resync(headerLen)
		return true
	}
	if len(s.buf) < total {
		return false // payload itself will arrive in a later fragment
	}

	payload := make([]byte, length)
	copy(payload, s.buf[headerLen:total])
	ev := Event{
		TrackID: s.guard.TrackID(),
		Offset:  statusOff,
		Delta:   s.delta,
		Status:  status,
		Data:    payload,
	}
	if isMeta {
		ev.MetaType = metaType
	}
	s.emitEvent(ev)
	s.advance(total)

	if isMeta && metaType == 0x2F && length == 0 {
		if len(s.buf) > 0 {
			off := s.base
			s.emitViolation(s.guard.violation(CodeTrailingData, off, s.buf[0],
				len(s.buf), s.guard.Remaining(off),
				"bytes follow end-of-track marker"))
			s.advance(len(s.buf))
		}
		s.state = scanDone
		return true
	}
	s.state = scanDelta
	return true
}

// resync discards skip bytes from the front of the buffer and then scans
// forward for the next plausible event start (a status byte, or a data byte
// when an implicit running status remains), realigning the parser there.
func (s *Scanner) resync(skip int) {
	if skip > len(s.buf) {
		skip = len(s.buf)
	}
	s.advance(skip)
	// Arm the silent sweep before inspecting bytes: fragment boundaries may
	// leave the buffer empty here, in which case the flag must survive until
	// the next Feed.
	s.resyncing = true
	for len(s.buf) > 0 {
		b := s.buf[0]
		if b >= 0x80 || s.running != 0 {
			s.resyncing = false
			break
		}
		s.advance(1)
	}
	// resyncing stays set until the event-handling switch reaches a real
	// status byte; this keeps cross-fragment sweeps silent.
	// Always land in scanEvent: a found status byte is parsed directly,
	// while an incomplete sweep stays silent until a status appears. Normal
	// event completion returns the machine to scanDelta.
	s.state = scanEvent
	s.deltaStart = s.base
}

// reportTruncation emits a single truncation violation for bytes that can
// never form a complete event without further input.
func (s *Scanner) reportTruncation() {
	if s.state == scanDone || len(s.buf) == 0 {
		return
	}
	off := s.deltaStart
	s.emitViolation(s.guard.violation(CodeTruncatedInput, off, s.buf[0],
		len(s.buf), s.guard.Remaining(off),
		"stream ended inside an incomplete delta-time or event"))
	s.state = scanDone
}

// advance drops n leading bytes and moves the base offset in lockstep.
func (s *Scanner) advance(n int) {
	if n <= 0 {
		return
	}
	if n > len(s.buf) {
		n = len(s.buf)
	}
	remaining := len(s.buf) - n
	copy(s.buf, s.buf[n:])
	s.buf = s.buf[:remaining]
	s.base += n
}

// compact drops n leading bytes from buf while reusing its backing array.
func compact(buf []byte, n int) []byte {
	if n <= 0 {
		return buf
	}
	if n >= len(buf) {
		return buf[:0]
	}
	remaining := len(buf) - n
	copy(buf, buf[n:])
	return buf[:remaining]
}

func (s *Scanner) emitEvent(ev Event) {
	s.rec.OnEvent(ev)
	if s.extra != nil {
		s.extra.OnEvent(ev)
	}
}

func (s *Scanner) emitViolation(v Violation) {
	s.rec.OnViolation(v)
	if s.extra != nil {
		s.extra.OnViolation(v)
	}
}
