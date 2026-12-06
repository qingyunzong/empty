package pfc

import (
	"errors"
	"fmt"
	"time"
)

// PauseEventKind identifies a state transition produced by a PauseReceiver.
type PauseEventKind uint8

const (
	// PauseApplied means an XOFF (or a refresh of an XOFF) was accepted.
	PauseApplied PauseEventKind = iota
	// PauseReleased means PauseTime=0 was accepted for a class.
	PauseReleased
	// PauseExpired means the local pause timer reached zero without a refresh.
	PauseExpired
	// PauseIgnored means a PFC frame arrived while the watchdog was in its
	// recovery window and was intentionally ignored.
	PauseIgnored
	// WatchdogTriggered means a class was continuously paused for longer than
	// detection time and local recovery started.
	WatchdogTriggered
	// WatchdogRecovered means the recovery window ended and normal PFC
	// processing resumed.
	WatchdogRecovered
)

// String returns a human-readable event name.
func (k PauseEventKind) String() string {
	switch k {
	case PauseApplied:
		return "applied"
	case PauseReleased:
		return "released"
	case PauseExpired:
		return "expired"
	case PauseIgnored:
		return "ignored"
	case WatchdogTriggered:
		return "watchdog-triggered"
	case WatchdogRecovered:
		return "watchdog-recovered"
	default:
		return "unknown"
	}
}

// PauseEvent is a per-class state transition observed by a PauseReceiver.
type PauseEvent struct {
	Kind   PauseEventKind
	Class  int
	Quanta uint16
}

// PauseTransition is returned by PauseBank.ApplyClass.
type PauseTransition struct {
	Class    int
	Active   bool
	Started  bool
	Ended    bool
	Deadline time.Duration
}

// PauseBank maintains one independent pause countdown timer per traffic class.
//
// Timers are absolute deadlines. In accordance with IEEE 802.3x/802.1Qbb,
// each newly received nonzero PAUSE value replaces the current timer value;
// PauseTime=0 clears it immediately. Periodic refresh frames therefore keep a
// pause alive without changing its duration.
type PauseBank struct {
	linkRate uint64
	deadline [PFCClassCount]time.Duration
	start    [PFCClassCount]time.Duration
}

// NewPauseBank constructs a pause timer bank for a link rate in bits/second.
func NewPauseBank(linkRateBitsPerSec uint64) (*PauseBank, error) {
	if linkRateBitsPerSec == 0 {
		return nil, errors.New("pfc: link rate must be positive")
	}
	return &PauseBank{linkRate: linkRateBitsPerSec}, nil
}

// LinkRate returns the configured link rate in bits/second.
func (b *PauseBank) LinkRate() uint64 { return b.linkRate }

// ApplyClass updates the timer for one class.
func (b *PauseBank) ApplyClass(tc int, quanta uint16, now time.Duration) PauseTransition {
	tr := PauseTransition{Class: tc}
	if tc < 0 || tc >= PFCClassCount {
		return tr
	}
	if quanta == 0 {
		wasActive := b.deadline[tc] > now || b.deadline[tc] != 0
		b.deadline[tc] = 0
		b.start[tc] = 0
		tr.Active = false
		tr.Ended = wasActive
		return tr
	}

	wasActive := b.deadline[tc] > now
	duration, err := PauseDuration(quanta, b.linkRate)
	if err != nil {
		return tr
	}
	deadline := now + duration
	b.deadline[tc] = deadline
	if !wasActive {
		b.start[tc] = now
		tr.Started = true
	}
	tr.Active = true
	tr.Deadline = deadline
	return tr
}

// Paused reports whether the class has an unexpired pause timer.
func (b *PauseBank) Paused(tc int, now time.Duration) bool {
	if tc < 0 || tc >= PFCClassCount {
		return false
	}
	return b.deadline[tc] > now
}

// Remaining returns the unexpired pause time for a class.
func (b *PauseBank) Remaining(tc int, now time.Duration) time.Duration {
	if tc < 0 || tc >= PFCClassCount || b.deadline[tc] <= now {
		return 0
	}
	return b.deadline[tc] - now
}

// Deadline returns the absolute deadline for a class, if one exists.
func (b *PauseBank) Deadline(tc int) (time.Duration, bool) {
	if tc < 0 || tc >= PFCClassCount || b.deadline[tc] == 0 {
		return 0, false
	}
	return b.deadline[tc], true
}

// Start returns the time at which the current continuous pause began.
func (b *PauseBank) Start(tc int) (time.Duration, bool) {
	if tc < 0 || tc >= PFCClassCount || b.deadline[tc] == 0 {
		return 0, false
	}
	return b.start[tc], true
}

// Stop clears a class timer immediately.
func (b *PauseBank) Stop(tc int) {
	if tc < 0 || tc >= PFCClassCount {
		return
	}
	b.deadline[tc] = 0
	b.start[tc] = 0
}

// ExpireDue clears timers whose deadlines have passed.
func (b *PauseBank) ExpireDue(now time.Duration) []PauseTransition {
	var out []PauseTransition
	for tc := 0; tc < PFCClassCount; tc++ {
		if b.deadline[tc] != 0 && now >= b.deadline[tc] {
			b.deadline[tc] = 0
			b.start[tc] = 0
			out = append(out, PauseTransition{Class: tc, Active: false, Ended: true})
		}
	}
	return out
}

// WatchdogConfig controls PFC deadlock detection and temporary recovery.
//
// When Enabled is true, a class that remains continuously paused for
// DetectionTime causes the receiver to ignore PAUSE frames for that class
// during RecoveryTime. This intentionally breaks a PFC cycle at the cost of
// possible packet loss, which is reported in WatchdogStats.
type WatchdogConfig struct {
	Enabled       bool
	DetectionTime time.Duration
	RecoveryTime  time.Duration
}

// Validate checks the watchdog timing configuration.
func (c WatchdogConfig) Validate() error {
	if !c.Enabled {
		return nil
	}
	if c.DetectionTime <= 0 {
		return errors.New("pfc: watchdog detection time must be positive")
	}
	if c.RecoveryTime <= 0 {
		return errors.New("pfc: watchdog recovery time must be positive")
	}
	return nil
}

// WatchdogStats reports deadlock detection and recovery activity.
type WatchdogStats struct {
	Triggers      uint64
	Recoveries    uint64
	IgnoredFrames uint64
	Drops         uint64

	TriggersByClass [PFCClassCount]uint64
	DropsByClass    [PFCClassCount]uint64
}

// PauseReceiver combines per-class pause timers with a PFC watchdog.
//
// It is the receive-side state of one port: it consumes PFC frames from a
// downstream neighbor and decides whether transmission of each traffic class
// may proceed.
type PauseReceiver struct {
	bank     *PauseBank
	watchdog WatchdogConfig

	observing     [PFCClassCount]bool
	pauseStart    [PFCClassCount]time.Duration
	ignoring      [PFCClassCount]bool
	recoveryUntil [PFCClassCount]time.Duration

	stats WatchdogStats
}

// NewPauseReceiver constructs a receiver for a link rate in bits/second.
func NewPauseReceiver(linkRateBitsPerSec uint64, cfg WatchdogConfig) (*PauseReceiver, error) {
	if err := cfg.Validate(); err != nil {
		return nil, err
	}
	bank, err := NewPauseBank(linkRateBitsPerSec)
	if err != nil {
		return nil, err
	}
	return &PauseReceiver{
		bank:     bank,
		watchdog: cfg,
	}, nil
}

// Bank exposes the underlying per-class timers.
func (r *PauseReceiver) Bank() *PauseBank { return r.bank }

// Receive applies a PFC frame and returns per-class transitions. PAUSE frames
// for classes in the watchdog recovery window are ignored.
func (r *PauseReceiver) Receive(frame PFCFrame, now time.Duration) []PauseEvent {
	var events []PauseEvent
	for tc := 0; tc < PFCClassCount; tc++ {
		if !frame.ClassEnabled(tc) {
			continue
		}
		quanta := frame.PauseTime[tc]
		if r.ignoring[tc] && now >= r.recoveryUntil[tc] {
			r.ignoring[tc] = false
			r.recoveryUntil[tc] = 0
			r.stats.Recoveries++
			events = append(events, PauseEvent{Kind: WatchdogRecovered, Class: tc})
		}
		if r.ignoring[tc] && now < r.recoveryUntil[tc] {
			r.stats.IgnoredFrames++
			events = append(events, PauseEvent{Kind: PauseIgnored, Class: tc, Quanta: quanta})
			continue
		}
		if quanta == 0 {
			r.bank.ApplyClass(tc, 0, now)
			r.observing[tc] = false
			r.pauseStart[tc] = 0
			events = append(events, PauseEvent{Kind: PauseReleased, Class: tc})
			continue
		}
		tr := r.bank.ApplyClass(tc, quanta, now)
		if tr.Started {
			r.observing[tc] = true
			r.pauseStart[tc] = now
		} else if r.bank.Paused(tc, now) && !r.observing[tc] {
			// A timer could have been installed by another path; treat any
			// active pause as observed.
			r.observing[tc] = true
			r.pauseStart[tc] = now
		}
		events = append(events, PauseEvent{Kind: PauseApplied, Class: tc, Quanta: quanta})
	}
	return events
}

// Paused reports whether transmission of tc is currently inhibited.
func (r *PauseReceiver) Paused(tc int, now time.Duration) bool {
	if tc < 0 || tc >= PFCClassCount {
		return false
	}
	return r.bank.Paused(tc, now)
}

// InRecovery reports whether tc is in a watchdog recovery window at now.
func (r *PauseReceiver) InRecovery(tc int, now time.Duration) bool {
	if tc < 0 || tc >= PFCClassCount {
		return false
	}
	return r.ignoring[tc] && now < r.recoveryUntil[tc]
}

// Stats returns a copy of the watchdog statistics.
func (r *PauseReceiver) Stats() WatchdogStats { return r.stats }

// ReportDrop records a packet that was lost while watchdog recovery was
// intentionally overriding PFC for a class.
func (r *PauseReceiver) ReportDrop(tc int) {
	if tc < 0 || tc >= PFCClassCount {
		return
	}
	r.stats.Drops++
	r.stats.DropsByClass[tc]++
}

// Tick expires pause timers and advances watchdog state. It returns the
// transitions that occurred at now.
func (r *PauseReceiver) Tick(now time.Duration) []PauseEvent {
	var events []PauseEvent

	for _, tr := range r.bank.ExpireDue(now) {
		r.observing[tr.Class] = false
		r.pauseStart[tr.Class] = 0
		events = append(events, PauseEvent{Kind: PauseExpired, Class: tr.Class})
	}

	for tc := 0; tc < PFCClassCount; tc++ {
		if r.ignoring[tc] && now >= r.recoveryUntil[tc] {
			r.ignoring[tc] = false
			r.recoveryUntil[tc] = 0
			r.stats.Recoveries++
			events = append(events, PauseEvent{Kind: WatchdogRecovered, Class: tc})
			continue
		}
		if !r.watchdog.Enabled || r.ignoring[tc] {
			continue
		}
		if r.observing[tc] && r.bank.Paused(tc, now) &&
			now >= r.pauseStart[tc]+r.watchdog.DetectionTime {
			r.bank.Stop(tc)
			r.observing[tc] = false
			r.pauseStart[tc] = 0
			r.ignoring[tc] = true
			r.recoveryUntil[tc] = now + r.watchdog.RecoveryTime
			r.stats.Triggers++
			r.stats.TriggersByClass[tc]++
			events = append(events, PauseEvent{Kind: WatchdogTriggered, Class: tc})
		}
	}
	return events
}

// NextDeadline returns the earliest timer or watchdog event that needs a call
// to Tick. If a deadline is already due, it returns now.
func (r *PauseReceiver) NextDeadline(now time.Duration) (time.Duration, bool) {
	var next time.Duration
	found := false
	consider := func(t time.Duration) {
		if t < now {
			t = now
		}
		if !found || t < next {
			next = t
			found = true
		}
	}
	for tc := 0; tc < PFCClassCount; tc++ {
		if deadline, ok := r.bank.Deadline(tc); ok {
			consider(deadline)
		}
		if r.ignoring[tc] {
			consider(r.recoveryUntil[tc])
		}
		if r.watchdog.Enabled && r.observing[tc] && r.bank.Paused(tc, now) {
			consider(r.pauseStart[tc] + r.watchdog.DetectionTime)
		}
	}
	return next, found
}

// String returns a compact description useful in logs.
func (r *PauseReceiver) String() string {
	return fmt.Sprintf("PauseReceiver{triggers=%d recoveries=%d drops=%d}",
		r.stats.Triggers, r.stats.Recoveries, r.stats.Drops)
}
