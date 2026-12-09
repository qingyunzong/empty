package trackscan

import "sync"

// Interceptor receives parsed events and realigned violations. A single
// Scanner never invokes an Interceptor concurrently; implementations shared
// across goroutines must provide their own synchronization.
type Interceptor interface {
	OnEvent(ev Event)
	OnViolation(v Violation)
}

// Recorder is the default Interceptor. It stores every emitted event and
// violation, optionally under an internal mutex so that a single Recorder
// can safely be shared by concurrent goroutines (useful for fuzzing
// harnesses that want an aggregate view).
type Recorder struct {
	mu         *sync.Mutex
	events     []Event
	violations []Violation
}

// NewRecorder creates a Recorder. Pass concurrent=true to serialize access
// with an internal mutex; a per-goroutine Recorder can leave it false for
// zero-lock operation.
func NewRecorder(concurrent bool) *Recorder {
	r := &Recorder{}
	if concurrent {
		r.mu = &sync.Mutex{}
	}
	return r
}

// OnEvent implements Interceptor.
func (r *Recorder) OnEvent(ev Event) {
	if r.mu != nil {
		r.mu.Lock()
		defer r.mu.Unlock()
	}
	r.events = append(r.events, ev)
}

// OnViolation implements Interceptor.
func (r *Recorder) OnViolation(v Violation) {
	if r.mu != nil {
		r.mu.Lock()
		defer r.mu.Unlock()
	}
	r.violations = append(r.violations, v)
}

// Events returns a copy of the recorded events.
func (r *Recorder) Events() []Event {
	if r.mu != nil {
		r.mu.Lock()
		defer r.mu.Unlock()
	}
	out := make([]Event, len(r.events))
	copy(out, r.events)
	return out
}

// Violations returns a copy of the recorded violations.
func (r *Recorder) Violations() []Violation {
	if r.mu != nil {
		r.mu.Lock()
		defer r.mu.Unlock()
	}
	out := make([]Violation, len(r.violations))
	copy(out, r.violations)
	return out
}

// Reset clears all recorded state.
func (r *Recorder) Reset() {
	if r.mu != nil {
		r.mu.Lock()
		defer r.mu.Unlock()
	}
	r.events = nil
	r.violations = nil
}

// Option customizes a Scanner at construction.
type Option func(*Scanner)

// WithInterceptor routes parsed events and violations to intercept in
// addition to the Scanner's built-in Recorder.
func WithInterceptor(intercept Interceptor) Option {
	return func(s *Scanner) {
		s.extra = intercept
	}
}

// WithBufferLimit caps the bytes the scanner may retain while waiting for a
// fragment that completes a delta-time or event. Zero keeps the default of
// DefaultMaxBuffer.
func WithBufferLimit(limit int) Option {
	return func(s *Scanner) {
		if limit > 0 {
			s.maxBuffer = limit
		}
	}
}

// DefaultMaxBuffer is the default retention cap (16 MiB).
const DefaultMaxBuffer = 16 << 20

// ScannerPool reuses Scanner instances across high-concurrency parsers.
// Get always returns a fully reset scanner; Put resets it before returning
// it to the pool.
type ScannerPool struct {
	pool     sync.Pool
	trackID  uint32
	physical int
	options  []Option
}

// NewScannerPool creates a pool whose scanners parse one track with the
// given guard parameters and options.
func NewScannerPool(trackID uint32, physicalLen int, options ...Option) *ScannerPool {
	p := &ScannerPool{trackID: trackID, physical: physicalLen, options: options}
	p.pool.New = func() any {
		return NewScanner(p.trackID, p.physical, p.options...)
	}
	return p
}

// Get returns a reset Scanner from the pool.
func (p *ScannerPool) Get() *Scanner {
	s := p.pool.Get().(*Scanner)
	s.Reset()
	return s
}

// Put resets the scanner and returns it to the pool.
func (p *ScannerPool) Put(s *Scanner) {
	if s == nil {
		return
	}
	s.Reset()
	p.pool.Put(s)
}
