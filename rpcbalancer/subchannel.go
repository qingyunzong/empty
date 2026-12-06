package rpcbalancer

import (
	"context"
	"sync"
	"sync/atomic"
	"time"
)

// StateListener receives the effective State after a lifecycle or health
// update. The state argument is the externally visible state.
type StateListener func(subchannel *Subchannel, state State)

// SubchannelConfig constructs a Subchannel.
type SubchannelConfig struct {
	Address Address
	Config  Config
}

// Subchannel represents one backend address and its transport/health state.
//
// The transport FSM owns the five lifecycle states. Health is overlaid on a
// READY transport: SERVING exposes READY, NOT_SERVING exposes
// TRANSIENT_FAILURE, and unknown health while the watch is starting exposes
// CONNECTING.
type Subchannel struct {
	address Address
	config  Config

	startOnce sync.Once
	closeOnce sync.Once
	stopOnce  sync.Once
	waitGroup sync.WaitGroup

	mu           sync.RWMutex
	transport    State
	health       HealthState
	conn         Conn
	healthStream HealthStream
	lifeContext  context.Context
	lifeCancel   context.CancelFunc
	stopChannel  chan struct{}
	dialCancel   context.CancelFunc
	watchCancel  context.CancelFunc
	listeners    map[int]StateListener
	nextListener int

	graceful   bool
	graceTimer *time.Timer
	closedDone chan struct{}

	inflight atomic.Int64
}

// NewSubchannel creates an IDLE Subchannel. It does not dial until Start is
// called.
func NewSubchannel(config SubchannelConfig) *Subchannel {
	resolved := config.Config.withDefaults()
	return &Subchannel{
		address:     config.Address,
		config:      resolved,
		transport:   StateIdle,
		health:      HealthUnknown,
		stopChannel: make(chan struct{}),
		listeners:   make(map[int]StateListener),
		closedDone:  make(chan struct{}),
	}
}

// Address returns the backend address.
func (s *Subchannel) Address() Address {
	return s.address
}

// Subscribe registers a state listener and returns an unsubscribe function.
func (s *Subchannel) Subscribe(listener StateListener) func() {
	if listener == nil {
		return func() {}
	}

	s.mu.Lock()
	id := s.nextListener
	s.nextListener++
	s.listeners[id] = listener
	s.mu.Unlock()

	return func() {
		s.mu.Lock()
		delete(s.listeners, id)
		s.mu.Unlock()
	}
}

// State returns the effective externally visible state after health overlay.
func (s *Subchannel) State() State {
	s.mu.RLock()
	defer s.mu.RUnlock()
	return s.effectiveLocked()
}

// TransportState returns the raw five-state transport lifecycle state.
func (s *Subchannel) TransportState() State {
	s.mu.RLock()
	defer s.mu.RUnlock()
	return s.transport
}

// Health returns the latest health-check status.
func (s *Subchannel) Health() HealthState {
	s.mu.RLock()
	defer s.mu.RUnlock()
	return s.health
}

// InFlight returns the number of outstanding Pick leases.
func (s *Subchannel) InFlight() int64 {
	return s.inflight.Load()
}

// ReportHealth injects a health status. The normal health-stream goroutine
// calls this; it is also useful for adapter-based watchers and tests.
func (s *Subchannel) ReportHealth(status HealthState) {
	s.applyHealth(status)
}

// Start launches the dial/reconnect loop. It is idempotent.
func (s *Subchannel) Start() {
	s.startOnce.Do(func() {
		s.mu.Lock()
		if s.transport == StateShutdown {
			s.mu.Unlock()
			return
		}
		ctx, cancel := context.WithCancel(context.Background())
		s.lifeContext = ctx
		s.lifeCancel = cancel
		s.waitGroup.Add(1)
		s.mu.Unlock()

		go s.run()
	})
}

// GracefulShutdown moves the Subchannel to SHUTDOWN and removes it from new
// picks. The active connection is retained until all Pick leases are released
// or timeout elapses.
func (s *Subchannel) GracefulShutdown(timeout time.Duration) {
	s.mu.Lock()
	if s.transport == StateShutdown {
		s.mu.Unlock()
		return
	}

	s.graceful = true
	s.transport = StateShutdown
	listeners := s.snapshotListenersLocked()
	stopChannel := s.stopChannel
	dialCancel := s.dialCancel
	watchCancel := s.watchCancel
	stream := s.healthStream
	conn := s.conn
	inflight := s.inflight.Load()

	if timeout > 0 && inflight > 0 {
		s.graceTimer = time.AfterFunc(timeout, s.forceGracefulClose)
	}
	s.mu.Unlock()

	for _, listener := range listeners {
		listener(s, StateShutdown)
	}

	if dialCancel != nil {
		dialCancel()
	}
	if watchCancel != nil {
		watchCancel()
	}
	closeHealthStream(stream)
	s.signalStop(stopChannel)

	if inflight == 0 && conn != nil {
		s.closeConnection(conn)
	}
}

// Close immediately shuts down the Subchannel and closes its transport.
func (s *Subchannel) Close() error {
	var closeErr error
	s.closeOnce.Do(func() {
		s.mu.Lock()
		s.graceful = false
		s.transport = StateShutdown
		listeners := s.snapshotListenersLocked()
		stopChannel := s.stopChannel
		lifeCancel := s.lifeCancel
		dialCancel := s.dialCancel
		watchCancel := s.watchCancel
		stream := s.healthStream
		conn := s.conn
		timer := s.graceTimer
		s.graceTimer = nil
		s.conn = nil
		s.healthStream = nil
		s.mu.Unlock()

		if timer != nil {
			timer.Stop()
		}
		if lifeCancel != nil {
			lifeCancel()
		}
		if dialCancel != nil {
			dialCancel()
		}
		if watchCancel != nil {
			watchCancel()
		}
		closeHealthStream(stream)
		if conn != nil {
			closeErr = conn.Close()
		}
		s.signalStop(stopChannel)

		for _, listener := range listeners {
			listener(s, StateShutdown)
		}

		s.waitGroup.Wait()
		close(s.closedDone)
	})
	return closeErr
}

// WaitClosed waits for Close to finish its internal goroutines.
func (s *Subchannel) WaitClosed(ctx context.Context) error {
	select {
	case <-s.closedDone:
		return nil
	case <-ctx.Done():
		return ctx.Err()
	}
}

func (s *Subchannel) acquire() (*PickResult, bool) {
	s.mu.Lock()
	if s.transport != StateReady || s.effectiveLocked() != StateReady || s.conn == nil {
		s.mu.Unlock()
		return nil, false
	}
	s.inflight.Add(1)
	address := s.address
	conn := s.conn
	s.mu.Unlock()

	result := &PickResult{
		Address:    address,
		Subchannel: s,
		Conn:       conn,
	}
	result.releaseFn = s.releaseLease
	return result, true
}

func (s *Subchannel) releaseLease() {
	remaining := s.inflight.Add(-1)
	if remaining > 0 {
		return
	}

	s.mu.Lock()
	if !s.graceful {
		s.mu.Unlock()
		return
	}
	conn := s.conn
	s.conn = nil
	timer := s.graceTimer
	s.graceTimer = nil
	s.mu.Unlock()

	if timer != nil {
		timer.Stop()
	}
	if conn != nil {
		s.closeConnection(conn)
	}
}

func (s *Subchannel) forceGracefulClose() {
	s.mu.Lock()
	conn := s.conn
	s.conn = nil
	s.graceTimer = nil
	s.mu.Unlock()

	if conn != nil {
		s.closeConnection(conn)
	}
}

func (s *Subchannel) run() {
	defer s.waitGroup.Done()
	backoff := s.config.InitialBackoff

	for {
		if s.stopped() {
			return
		}
		if !s.changeTransport(StateConnecting) {
			return
		}

		conn, err := s.dialOnce()
		if err != nil {
			if s.stopped() {
				return
			}
			s.changeTransport(StateTransientFailure)
			if !s.waitBackoff(backoff) {
				return
			}
			backoff = nextBackoff(backoff, s.config.MaxBackoff)
			continue
		}

		backoff = s.config.InitialBackoff
		if !s.attachConnection(conn) {
			s.closeConnection(conn)
			return
		}
		if !s.changeTransport(StateReady) {
			s.closeConnection(conn)
			return
		}

		s.serveSession(conn)
	}
}

func (s *Subchannel) dialOnce() (Conn, error) {
	s.mu.RLock()
	parent := s.lifeContext
	timeout := s.config.DialTimeout
	s.mu.RUnlock()

	if parent == nil {
		parent = context.Background()
	}

	var dialContext context.Context
	var cancel context.CancelFunc
	if timeout > 0 {
		dialContext, cancel = context.WithTimeout(parent, timeout)
	} else {
		dialContext, cancel = context.WithCancel(parent)
	}

	s.setDialCancel(cancel)
	defer func() {
		s.setDialCancel(nil)
		cancel()
	}()

	return s.config.Dialer.Dial(dialContext, s.address)
}

func (s *Subchannel) serveSession(conn Conn) {
	watchContext, watchCancel := context.WithCancel(s.lifeContext)
	stream, err := s.openHealthStream(watchContext, conn)
	if err != nil {
		watchCancel()
		s.clearSessionConnection(conn)
		s.closeConnection(conn)
		s.changeTransport(StateTransientFailure)
		return
	}

	var healthDone <-chan struct{}
	if stream != nil {
		s.setHealthStream(stream, watchCancel)
		done := make(chan struct{})
		healthDone = done
		s.waitGroup.Add(1)
		go s.runHealthStream(stream, done)
	} else {
		watchCancel()
	}

	select {
	case <-s.stopChannel:
		if stream != nil {
			watchCancel()
			closeHealthStream(stream)
		}
		return
	case <-s.lifeContext.Done():
		if stream != nil {
			watchCancel()
			closeHealthStream(stream)
		}
		return
	case <-conn.Done():
	case <-healthDone:
	}

	if stream != nil {
		watchCancel()
		closeHealthStream(stream)
	}

	s.mu.Lock()
	graceful := s.graceful
	current := s.conn
	s.conn = nil
	s.healthStream = nil
	s.watchCancel = nil
	s.health = HealthUnknown
	s.mu.Unlock()

	if graceful {
		return
	}
	if current != nil {
		s.closeConnection(current)
	}
	s.changeTransport(StateTransientFailure)
}

func (s *Subchannel) openHealthStream(ctx context.Context, conn Conn) (HealthStream, error) {
	watcher, ok := conn.(HealthWatcher)
	if !ok {
		s.applyHealth(HealthServing)
		return nil, nil
	}
	return watcher.WatchHealth(ctx)
}

func (s *Subchannel) runHealthStream(stream HealthStream, done chan struct{}) {
	defer s.waitGroup.Done()
	defer close(done)

	for {
		status, err := stream.Recv()
		if err != nil {
			s.applyHealth(HealthNotServing)
			return
		}
		if status != HealthUnknown && status != HealthServing && status != HealthNotServing {
			status = HealthUnknown
		}
		s.applyHealth(status)
	}
}

func (s *Subchannel) waitBackoff(duration time.Duration) bool {
	timer := time.NewTimer(duration)
	defer timer.Stop()

	select {
	case <-timer.C:
		return true
	case <-s.stopChannel:
		return false
	case <-s.lifeContext.Done():
		return false
	}
}

func (s *Subchannel) attachConnection(conn Conn) bool {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.transport == StateShutdown {
		return false
	}
	select {
	case <-s.stopChannel:
		return false
	default:
	}
	s.conn = conn
	s.health = HealthUnknown
	return true
}

func (s *Subchannel) clearSessionConnection(conn Conn) {
	s.mu.Lock()
	if s.conn == conn {
		s.conn = nil
	}
	s.healthStream = nil
	s.watchCancel = nil
	s.health = HealthUnknown
	s.mu.Unlock()
}

func (s *Subchannel) setDialCancel(cancel context.CancelFunc) {
	s.mu.Lock()
	s.dialCancel = cancel
	s.mu.Unlock()
}

func (s *Subchannel) setHealthStream(stream HealthStream, cancel context.CancelFunc) {
	s.mu.Lock()
	s.healthStream = stream
	s.watchCancel = cancel
	s.mu.Unlock()
}

func (s *Subchannel) applyHealth(status HealthState) {
	s.mu.Lock()
	oldEffective := s.effectiveLocked()
	s.health = status
	newEffective := s.effectiveLocked()
	listeners := s.snapshotListenersLocked()
	s.mu.Unlock()

	if oldEffective != newEffective {
		s.notify(listeners, newEffective)
	}
}

func (s *Subchannel) changeTransport(next State) bool {
	s.mu.Lock()
	if next == s.transport {
		s.mu.Unlock()
		return true
	}
	if !validTransportTransition(s.transport, next) {
		s.mu.Unlock()
		return false
	}

	oldEffective := s.effectiveLocked()
	s.transport = next
	newEffective := s.effectiveLocked()
	listeners := s.snapshotListenersLocked()
	s.mu.Unlock()

	if oldEffective != newEffective {
		s.notify(listeners, newEffective)
	}
	return true
}

func (s *Subchannel) effectiveLocked() State {
	switch s.transport {
	case StateIdle:
		return StateIdle
	case StateConnecting:
		return StateConnecting
	case StateTransientFailure:
		return StateTransientFailure
	case StateShutdown:
		return StateShutdown
	case StateReady:
		switch s.health {
		case HealthServing:
			return StateReady
		case HealthNotServing:
			return StateTransientFailure
		default:
			return StateConnecting
		}
	default:
		return s.transport
	}
}

func (s *Subchannel) snapshotListenersLocked() []StateListener {
	listeners := make([]StateListener, 0, len(s.listeners))
	for _, listener := range s.listeners {
		listeners = append(listeners, listener)
	}
	return listeners
}

func (s *Subchannel) notify(listeners []StateListener, state State) {
	for _, listener := range listeners {
		listener(s, state)
	}
}

func (s *Subchannel) stopped() bool {
	s.mu.RLock()
	transport := s.transport
	stopChannel := s.stopChannel
	s.mu.RUnlock()

	if transport == StateShutdown {
		return true
	}
	if stopChannel == nil {
		return false
	}
	select {
	case <-stopChannel:
		return true
	default:
		return false
	}
}

func (s *Subchannel) signalStop(channel chan struct{}) {
	if channel == nil {
		return
	}
	s.stopOnce.Do(func() {
		close(channel)
	})
}

func (s *Subchannel) closeConnection(conn Conn) {
	if conn != nil {
		_ = conn.Close()
	}
}

func closeHealthStream(stream HealthStream) {
	if stream != nil {
		_ = stream.Close()
	}
}

func validTransportTransition(from, to State) bool {
	if to == StateShutdown {
		return from != StateShutdown
	}
	switch from {
	case StateIdle:
		return to == StateConnecting
	case StateConnecting:
		return to == StateReady || to == StateTransientFailure
	case StateReady:
		return to == StateConnecting || to == StateTransientFailure
	case StateTransientFailure:
		return to == StateConnecting
	case StateShutdown:
		return false
	default:
		return false
	}
}

func nextBackoff(current, maximum time.Duration) time.Duration {
	next := current * 2
	if next <= 0 || next > maximum {
		return maximum
	}
	return next
}
