package openvpn

import (
	"container/list"
	"errors"
	"fmt"
	"sync"
)

const DefaultMaxSessions = 1024

var (
	ErrReplay             = errors.New("openvpn: replay sequence")
	ErrSequenceTooOld     = errors.New("openvpn: sequence outside 64-bit sliding window")
	ErrFrameHasNoSequence = errors.New("openvpn: frame has no control sequence")
)

type SessionKey struct {
	ConnectionID string
	SessionID    [SessionIDSize]byte
}

type Window struct {
	maximum     uint64
	bitmap      uint64
	initialized bool
}

func NewWindow() *Window {
	return &Window{}
}

func (w *Window) Check(sequence uint64) error {
	if w == nil {
		return errors.New("openvpn: nil replay window")
	}
	if !w.initialized {
		w.maximum = sequence
		w.bitmap = 1
		w.initialized = true
		return nil
	}

	if sequence > w.maximum {
		shift := sequence - w.maximum
		if shift >= 64 {
			w.bitmap = 0
		} else {
			w.bitmap <<= shift
		}
		w.maximum = sequence
		w.bitmap |= 1
		return nil
	}

	delta := w.maximum - sequence
	if delta >= 64 {
		return fmt.Errorf("%w: sequence %d is %d behind maximum %d", ErrSequenceTooOld, sequence, delta, w.maximum)
	}

	bit := uint64(1) << delta
	if w.bitmap&bit != 0 {
		return fmt.Errorf("%w: sequence %d at offset %d", ErrReplay, sequence, delta)
	}

	w.bitmap |= bit
	return nil
}

func (w *Window) Reset() {
	if w != nil {
		*w = Window{}
	}
}

func (w *Window) Maximum() uint64 {
	if w == nil {
		return 0
	}
	return w.maximum
}

func (w *Window) Bitmap() uint64 {
	if w == nil {
		return 0
	}
	return w.bitmap
}

type ReplayOption func(*ReplayChecker)

func WithMaxSessions(maxSessions int) ReplayOption {
	return func(checker *ReplayChecker) {
		checker.maxSessions = maxSessions
	}
}

type checkerEntry struct {
	key    SessionKey
	window *Window
}

type ReplayChecker struct {
	mu          sync.Mutex
	maxSessions int
	windows     map[SessionKey]*list.Element
	lru         list.List
}

type ReplayGuard = ReplayChecker

func NewReplayChecker(options ...ReplayOption) *ReplayChecker {
	checker := &ReplayChecker{
		maxSessions: DefaultMaxSessions,
		windows:     make(map[SessionKey]*list.Element),
	}
	for _, option := range options {
		option(checker)
	}
	if checker.maxSessions <= 0 {
		checker.maxSessions = DefaultMaxSessions
	}
	checker.lru.Init()
	return checker
}

func NewReplayGuard(options ...ReplayOption) *ReplayChecker {
	return NewReplayChecker(options...)
}

func (c *ReplayChecker) Check(key SessionKey, sequence uint64) error {
	c.mu.Lock()
	defer c.mu.Unlock()

	element, exists := c.windows[key]
	if !exists {
		if c.maxSessions > 0 && c.lru.Len() >= c.maxSessions {
			oldest := c.lru.Back()
			if oldest != nil {
				c.lru.Remove(oldest)
				delete(c.windows, oldest.Value.(*checkerEntry).key)
			}
		}

		entry := &checkerEntry{key: key, window: NewWindow()}
		element = c.lru.PushFront(entry)
		c.windows[key] = element
	} else {
		c.lru.MoveToFront(element)
	}

	return element.Value.(*checkerEntry).window.Check(sequence)
}

func (c *ReplayChecker) Reset(key SessionKey) {
	c.mu.Lock()
	defer c.mu.Unlock()
	if element, exists := c.windows[key]; exists {
		c.lru.Remove(element)
		delete(c.windows, key)
	}
}

func (c *ReplayChecker) ResetConnection(connectionID string) int {
	c.mu.Lock()
	defer c.mu.Unlock()

	removed := 0
	for key, element := range c.windows {
		if key.ConnectionID == connectionID {
			c.lru.Remove(element)
			delete(c.windows, key)
			removed++
		}
	}
	return removed
}

func (c *ReplayChecker) ResetAll() {
	c.mu.Lock()
	defer c.mu.Unlock()
	c.windows = make(map[SessionKey]*list.Element)
	c.lru.Init()
}

func (c *ReplayChecker) SessionCount() int {
	c.mu.Lock()
	defer c.mu.Unlock()
	return len(c.windows)
}

type Verdict uint8

const (
	VerdictIgnored Verdict = iota
	VerdictAccepted
	VerdictDuplicate
	VerdictStale
)

type Auditor struct {
	Checker      *ReplayChecker
	ConnectionID string
}

func NewAuditor(connectionID string, checker *ReplayChecker) *Auditor {
	if checker == nil {
		checker = NewReplayChecker()
	}
	return &Auditor{Checker: checker, ConnectionID: connectionID}
}

func (a *Auditor) CheckFrame(frame *Frame) error {
	sequence, ok := frame.ControlSequence()
	if !ok {
		return fmt.Errorf("%w: opcode %s has no control sequence", ErrFrameHasNoSequence, frame.Opcode)
	}
	key := SessionKey{ConnectionID: a.ConnectionID, SessionID: frame.SessionID}
	return a.Checker.Check(key, sequence)
}

func (a *Auditor) CheckSequence(frame *Frame, sequence uint64) error {
	key := SessionKey{ConnectionID: a.ConnectionID, SessionID: frame.SessionID}
	return a.Checker.Check(key, sequence)
}

func (a *Auditor) Observe(frame *Frame) (Verdict, error) {
	if frame == nil {
		return VerdictIgnored, ErrNilFrame
	}

	if frame.Opcode.IsHardReset() {
		a.Checker.ResetConnection(a.ConnectionID)
	}

	_, hasSequence := frame.ControlSequence()
	if !hasSequence {
		return VerdictIgnored, nil
	}

	err := a.CheckFrame(frame)
	if err == nil {
		return VerdictAccepted, nil
	}
	if errors.Is(err, ErrReplay) {
		return VerdictDuplicate, err
	}
	if errors.Is(err, ErrSequenceTooOld) {
		return VerdictStale, err
	}
	return VerdictIgnored, err
}
