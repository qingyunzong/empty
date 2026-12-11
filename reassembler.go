package cyphal

import (
	"errors"
	"fmt"
	"sync"
	"unsafe"
)

const (
	// WorkingMemoryLimit is the maximum estimated working memory of one
	// Reassembler, including its preallocated payload arena.
	WorkingMemoryLimit = 128 << 10

	DefaultMaxPayload   = 4096
	DefaultMaxTransfers = 16
	DefaultMaxFrameData = MaxFrameData
)

// CRCLayout selects where the 16-bit transfer CRC is stored inside the
// multi-frame transfer payload.
type CRCLayout uint8

const (
	// CRCAuto accepts a trailing CRC first, then falls back to a leading CRC.
	// It is the default for reception.
	CRCAuto CRCLayout = iota
	// CRCTrailer places the little-endian CRC after the application payload.
	// This is the layout emitted by Encoder when CRCAuto is selected.
	CRCTrailer
	// CRCPrefix places the little-endian CRC before the application payload.
	// It is provided for interoperability with legacy UAVCAN/DroneCAN peers.
	CRCPrefix
)

func (l CRCLayout) valid() bool {
	return l == CRCAuto || l == CRCTrailer || l == CRCPrefix
}

// Options configures a Reassembler. The zero value is valid and selects the
// defaults: 4 KiB maximum payload, 16 concurrent transfer contexts, 64-byte
// maximum frame data, and automatic CRC layout detection.
type Options struct {
	MaxPayload   int
	MaxTransfers int
	MaxFrameData int
	CRCLayout    CRCLayout
}

func (o Options) normalized() Options {
	if o.MaxPayload == 0 {
		o.MaxPayload = DefaultMaxPayload
	}
	if o.MaxTransfers == 0 {
		o.MaxTransfers = DefaultMaxTransfers
	}
	if o.MaxFrameData == 0 {
		o.MaxFrameData = DefaultMaxFrameData
	}
	return o
}

func (o Options) validate() error {
	if o.MaxPayload < 1 {
		return fmt.Errorf("%w: MaxPayload must be positive", ErrInvalidOptions)
	}
	if o.MaxPayload > WorkingMemoryLimit {
		return fmt.Errorf("%w: MaxPayload %d exceeds working-memory limit", ErrInvalidOptions, o.MaxPayload)
	}
	if o.MaxTransfers < 1 {
		return fmt.Errorf("%w: MaxTransfers must be positive", ErrInvalidOptions)
	}
	if o.MaxFrameData < 2 || o.MaxFrameData > MaxFrameData {
		return fmt.Errorf("%w: MaxFrameData must be in [2, %d]", ErrInvalidOptions, MaxFrameData)
	}
	if !o.CRCLayout.valid() {
		return fmt.Errorf("%w: unknown CRC layout %d", ErrInvalidOptions, o.CRCLayout)
	}
	if int64(o.MaxTransfers) > int64(WorkingMemoryLimit)/(int64(o.MaxPayload)+2) {
		return fmt.Errorf("%w: %d payload bytes x %d transfers exceed %d bytes",
			ErrInvalidOptions, o.MaxPayload, o.MaxTransfers, WorkingMemoryLimit)
	}
	if o.estimatedMemoryBytes() > WorkingMemoryLimit {
		return fmt.Errorf("%w: estimated working memory %d exceeds %d bytes",
			ErrInvalidOptions, o.estimatedMemoryBytes(), WorkingMemoryLimit)
	}
	return nil
}

func (o Options) estimatedMemoryBytes() int {
	payload := int64(o.MaxTransfers) * (int64(o.MaxPayload) + 2)
	metadata := int64(o.MaxTransfers) * int64(unsafe.Sizeof(slot{}))
	return int(payload + metadata + int64(unsafe.Sizeof(Reassembler{})))
}

// Transfer is a fully validated transfer payload.
type Transfer struct {
	CANID       uint32
	Session     uint32
	TransferID  uint8
	Payload     []byte
	CRC         uint16
	Frames      int
	SingleFrame bool
}

// Stats is a snapshot of reassembler counters.
type Stats struct {
	Frames               uint64
	SingleFrameTransfers uint64
	MultiFrameTransfers  uint64
	RejectedFrames       uint64
	CRCErrors            uint64
	Evictions            uint64
}

type slot struct {
	buf        []byte
	lastUsed   uint64
	canID      uint32
	session    uint32
	payloadLen int
	frames     int
	fragSize   int
	tid        uint8
	lastToggle uint8
	active     bool
}

// Reassembler is a bounded, concurrency-safe Cyphal/CAN transfer reassembler.
//
// Contexts are keyed by (session, transfer ID), so frames from interleaved
// transfer IDs cannot be spliced into one another. A transfer context uses a
// fixed slice of the preallocated arena; when all contexts are busy, the
// least-recently-used context is evicted instead of growing any table.
type Reassembler struct {
	mu       sync.Mutex
	opts     Options
	arena    []byte
	slots    []slot
	sequence uint64
	stats    Stats
}

// New creates a Reassembler. At most one Options value may be supplied.
func New(options ...Options) (*Reassembler, error) {
	if len(options) > 1 {
		return nil, fmt.Errorf("%w: at most one Options value is accepted", ErrInvalidOptions)
	}
	o := Options{}
	if len(options) == 1 {
		o = options[0]
	}
	o = o.normalized()
	if err := o.validate(); err != nil {
		return nil, err
	}

	stride := o.MaxPayload + 2
	r := &Reassembler{
		opts:  o,
		arena: make([]byte, stride*o.MaxTransfers),
		slots: make([]slot, o.MaxTransfers),
	}
	for i := range r.slots {
		r.slots[i].buf = r.arena[i*stride : (i+1)*stride]
	}
	return r, nil
}

// MustNew is New with a panic on configuration errors. It is intended for
// package-level initialization.
func MustNew(options ...Options) *Reassembler {
	r, err := New(options...)
	if err != nil {
		panic(err)
	}
	return r
}

// Options returns the effective configuration.
func (r *Reassembler) Options() Options {
	r.mu.Lock()
	defer r.mu.Unlock()
	return r.opts
}

// WorkingMemoryBytes reports the preallocated payload arena plus the storage
// for the Reassembler and its slot metadata. It never exceeds
// WorkingMemoryLimit.
func (r *Reassembler) WorkingMemoryBytes() int {
	r.mu.Lock()
	defer r.mu.Unlock()
	return int(unsafe.Sizeof(*r)) +
		cap(r.arena) +
		cap(r.slots)*int(unsafe.Sizeof(slot{}))
}

// Stats returns a race-free snapshot of the counters.
func (r *Reassembler) Stats() Stats {
	r.mu.Lock()
	defer r.mu.Unlock()
	return r.stats
}

// ActiveTransfers returns the number of incomplete multi-frame contexts.
func (r *Reassembler) ActiveTransfers() int {
	r.mu.Lock()
	defer r.mu.Unlock()
	n := 0
	for i := range r.slots {
		if r.slots[i].active {
			n++
		}
	}
	return n
}

// DropIncomplete discards every incomplete transfer and returns how many were
// dropped. It is useful when the caller knows that an input segment ended and
// no further frames can arrive for the current contexts.
func (r *Reassembler) DropIncomplete() int {
	r.mu.Lock()
	defer r.mu.Unlock()
	n := 0
	for i := range r.slots {
		if r.slots[i].active {
			n++
			r.resetSlot(i)
		}
	}
	return n
}

// Reset drops all incomplete transfers and zeroes statistics.
func (r *Reassembler) Reset() {
	r.mu.Lock()
	defer r.mu.Unlock()
	for i := range r.slots {
		r.resetSlot(i)
	}
	r.sequence = 0
	r.stats = Stats{}
}

// Push consumes one transport frame and returns a completed transfer, if any.
// A nil result with a nil error means the frame was accepted but the transfer
// is not complete yet.
//
// The returned transfer owns a private copy of Payload.
func (r *Reassembler) Push(frame Frame) (*Transfer, error) {
	r.mu.Lock()
	defer r.mu.Unlock()

	tr, slotIndex, complete, err := r.acceptLocked(frame)
	if err != nil {
		r.stats.RejectedFrames++
		return nil, err
	}
	if !complete {
		return nil, nil
	}
	out := tr
	out.Payload = append([]byte(nil), tr.Payload...)
	if slotIndex >= 0 {
		r.resetSlot(slotIndex)
	}
	return &out, nil
}

// PushFunc is the zero-copy, zero-allocation hot path. The callback runs while
// the reassembler lock is held; it must not call back into the Reassembler and
// must not retain Transfer.Payload after returning.
func (r *Reassembler) PushFunc(frame Frame, sink func(Transfer) error) error {
	r.mu.Lock()
	defer r.mu.Unlock()

	tr, slotIndex, complete, err := r.acceptLocked(frame)
	if err != nil {
		r.stats.RejectedFrames++
		return err
	}
	if !complete {
		return nil
	}
	if sink != nil {
		err = sink(tr)
	}
	if slotIndex >= 0 {
		r.resetSlot(slotIndex)
	}
	return err
}

func (r *Reassembler) acceptLocked(frame Frame) (Transfer, int, bool, error) {
	r.stats.Frames++
	if err := frame.Validate(r.opts.MaxFrameData); err != nil {
		return Transfer{}, -1, false, err
	}
	r.sequence++

	data := frame.Data
	tail := ParseTailByte(data[len(data)-1])
	session := SessionKey(frame.CANID)
	tid := tail.TransferID()

	if tail.StartOfTransfer() {
		if err := tail.Validate(); err != nil {
			return Transfer{}, -1, false, err
		}
		if tail.EndOfTransfer() {
			payloadLen := len(data) - 1
			if payloadLen > r.opts.MaxPayload {
				return Transfer{}, -1, false, fmt.Errorf(
					"%w: %d > %d", ErrPayloadTooLarge, payloadLen, r.opts.MaxPayload)
			}
			if active := r.find(session, tid); active >= 0 {
				r.resetSlot(active)
			}
			r.stats.SingleFrameTransfers++
			return Transfer{
				CANID:       frame.CANID,
				Session:     session,
				TransferID:  tid,
				Payload:     data[:payloadLen],
				Frames:      1,
				SingleFrame: true,
			}, -1, true, nil
		}

		if len(data) < 2 {
			return Transfer{}, -1, false, fmt.Errorf(
				"%w: first multi-frame frame has no data bytes", ErrInvalidFrameLength)
		}
		index := r.find(session, tid)
		if index < 0 {
			index = r.allocSlotLocked()
		}
		s := &r.slots[index]
		if len(data)-1 > len(s.buf) {
			r.resetSlot(index)
			return Transfer{}, -1, false, fmt.Errorf(
				"%w: first frame carries %d payload bytes, limit is %d",
				ErrPayloadTooLarge, len(data)-1, len(s.buf))
		}
		r.resetSlot(index)
		s.active = true
		s.buf = s.buf[:cap(s.buf)]
		s.canID = frame.CANID
		s.session = session
		s.tid = tid
		s.lastToggle = 0
		s.fragSize = len(data)
		s.payloadLen = copy(s.buf, data[:len(data)-1])
		s.frames = 1
		s.lastUsed = r.sequence
		return Transfer{}, index, false, nil
	}

	index := r.find(session, tid)
	if index < 0 {
		if r.sessionHasActive(session) {
			return Transfer{}, -1, false, fmt.Errorf(
				"%w: session %#x TID %d", ErrUnexpectedTransferID, session, tid)
		}
		return Transfer{}, -1, false, fmt.Errorf(
			"%w: session %#x TID %d", ErrMissingStart, session, tid)
	}
	s := &r.slots[index]
	if len(data) < 2 {
		r.resetSlot(index)
		return Transfer{}, -1, false, fmt.Errorf(
			"%w: continuation frame has no data bytes", ErrInvalidFrameLength)
	}
	expectedToggle := s.lastToggle ^ 1
	if boolToByte(tail.ToggleBit()) != expectedToggle {
		r.resetSlot(index)
		return Transfer{}, -1, false, fmt.Errorf(
			"%w: expected %d, got %d", ErrUnexpectedToggle, expectedToggle, boolToByte(tail.ToggleBit()))
	}
	if len(data) > s.fragSize {
		r.resetSlot(index)
		return Transfer{}, -1, false, fmt.Errorf(
			"%w: %d > first frame size %d", ErrInvalidFrameLength, len(data), s.fragSize)
	}
	if !tail.EndOfTransfer() && len(data) != s.fragSize {
		r.resetSlot(index)
		return Transfer{}, -1, false, fmt.Errorf(
			"%w: non-final frame has %d bytes, expected %d", ErrInvalidFrameLength, len(data), s.fragSize)
	}
	payloadLen := len(data) - 1
	if s.payloadLen+payloadLen > len(s.buf) {
		r.resetSlot(index)
		return Transfer{}, -1, false, fmt.Errorf(
			"%w: transfer exceeds %d bytes", ErrPayloadTooLarge, r.opts.MaxPayload+2)
	}
	copy(s.buf[s.payloadLen:], data[:payloadLen])
	s.payloadLen += payloadLen
	s.frames++
	s.lastToggle = boolToByte(tail.ToggleBit())
	s.lastUsed = r.sequence

	if !tail.EndOfTransfer() {
		return Transfer{}, index, false, nil
	}
	if s.payloadLen < 2 {
		r.resetSlot(index)
		return Transfer{}, -1, false, fmt.Errorf("%w: %d bytes", ErrTruncatedTransfer, s.payloadLen)
	}
	payload, crc, ok := decodeTransferCRC(s.buf[:s.payloadLen], r.opts.CRCLayout)
	if !ok {
		r.stats.CRCErrors++
		r.resetSlot(index)
		return Transfer{}, -1, false, ErrTransferCRC
	}
	tr := Transfer{
		CANID:      s.canID,
		Session:    s.session,
		TransferID: s.tid,
		Payload:    payload,
		CRC:        crc,
		Frames:     s.frames,
	}
	r.stats.MultiFrameTransfers++
	return tr, index, true, nil
}

func (r *Reassembler) find(session uint32, tid uint8) int {
	for i := range r.slots {
		s := &r.slots[i]
		if s.active && s.session == session && s.tid == tid {
			return i
		}
	}
	return -1
}

func (r *Reassembler) sessionHasActive(session uint32) bool {
	for i := range r.slots {
		s := &r.slots[i]
		if s.active && s.session == session {
			return true
		}
	}
	return false
}

func (r *Reassembler) allocSlotLocked() int {
	oldest := 0
	for i := range r.slots {
		if !r.slots[i].active {
			return i
		}
		if r.slots[i].lastUsed < r.slots[oldest].lastUsed {
			oldest = i
		}
	}
	r.stats.Evictions++
	r.resetSlot(oldest)
	return oldest
}

func (r *Reassembler) resetSlot(index int) {
	s := &r.slots[index]
	// Keep the arena-backed buffer capacity; only the used length is reset.
	s.buf = s.buf[:cap(s.buf)]
	s.active = false
	s.canID = 0
	s.session = 0
	s.tid = 0
	s.lastToggle = 0
	s.payloadLen = 0
	s.frames = 0
	s.fragSize = 0
	s.lastUsed = 0
}

func decodeTransferCRC(data []byte, layout CRCLayout) ([]byte, uint16, bool) {
	if len(data) < 2 {
		return nil, 0, false
	}
	if layout == CRCTrailer || layout == CRCAuto {
		if payload, crc, ok := decodeCRCTrailer(data); ok {
			return payload, crc, true
		}
	}
	if layout == CRCPrefix || layout == CRCAuto {
		if payload, crc, ok := decodeCRCPrefix(data); ok {
			return payload, crc, true
		}
	}
	return nil, 0, false
}

func decodeCRCTrailer(data []byte) ([]byte, uint16, bool) {
	n := len(data)
	got := uint16(data[n-2]) | uint16(data[n-1])<<8
	want := CRC16CCITTFalse(data[:n-2])
	return data[:n-2], got, got == want
}

func decodeCRCPrefix(data []byte) ([]byte, uint16, bool) {
	got := uint16(data[0]) | uint16(data[1])<<8
	want := CRC16CCITTFalse(data[2:])
	return data[2:], got, got == want
}

func boolToByte(v bool) uint8 {
	if v {
		return 1
	}
	return 0
}

var (
	ErrInvalidOptions       = errors.New("cyphal: invalid options")
	ErrMissingStart         = errors.New("cyphal: continuation without start of transfer")
	ErrUnexpectedTransferID = errors.New("cyphal: unexpected transfer ID")
	ErrUnexpectedToggle     = errors.New("cyphal: unexpected toggle bit")
	ErrInvalidFrameLength   = errors.New("cyphal: invalid frame length")
	ErrPayloadTooLarge      = errors.New("cyphal: transfer payload exceeds limit")
	ErrTruncatedTransfer    = errors.New("cyphal: truncated transfer")
	ErrTransferCRC          = errors.New("cyphal: transfer CRC mismatch")
)
