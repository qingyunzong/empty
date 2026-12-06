package rpcbalancer

import (
	"sync"
	"sync/atomic"
)

// Picker is an immutable routing snapshot published by a balancer policy.
type Picker interface {
	State() State
	Pick(options PickOptions) (*PickResult, error)
}

// PickResult is a selected Subchannel and its transport connection.
// Release must be called after the RPC finishes so graceful shutdown can
// drain the connection without interrupting in-flight work.
type PickResult struct {
	Address    Address
	Subchannel *Subchannel
	Conn       Conn

	releaseOnce sync.Once
	releaseFn   func()
}

// Release returns the Pick lease to its Subchannel. It is safe to call more
// than once.
func (r *PickResult) Release() {
	r.releaseOnce.Do(func() {
		if r.releaseFn != nil {
			r.releaseFn()
		}
	})
}

type snapshotPicker struct {
	state   State
	ready   []*Subchannel
	counter *atomic.Uint64
}

func (p *snapshotPicker) State() State {
	return p.state
}

// ReadyAddresses returns the addresses in this immutable ready snapshot.
func (p *snapshotPicker) ReadyAddresses() []Address {
	addresses := make([]Address, 0, len(p.ready))
	for _, subchannel := range p.ready {
		addresses = append(addresses, subchannel.Address())
	}
	return addresses
}

// Pick performs the snapshot selection. The RoundRobin counter is atomic and
// lock-free; PickFirst leaves counter nil and always uses its pinned first
// entry.
func (p *snapshotPicker) Pick(PickOptions) (*PickResult, error) {
	if len(p.ready) == 0 {
		cause := ErrNoReadySubchannel
		if p.state == StateTransientFailure {
			cause = ErrTransientFailure
		}
		return nil, &PickError{State: p.state, Cause: cause}
	}

	if p.counter != nil {
		sequence := p.counter.Add(1)
		start := int((sequence - 1) % uint64(len(p.ready)))
		for offset := 0; offset < len(p.ready); offset++ {
			index := (start + offset) % len(p.ready)
			if result, ok := p.ready[index].acquire(); ok {
				return result, nil
			}
		}
	} else {
		for _, subchannel := range p.ready {
			if result, ok := subchannel.acquire(); ok {
				return result, nil
			}
		}
	}

	return nil, &PickError{State: p.state, Cause: ErrStalePicker}
}

type staticPicker struct {
	state State
	cause error
}

// ReadyAddresses implements the optional ready-set inspection interface.
func (p *staticPicker) ReadyAddresses() []Address {
	return nil
}

func (p *staticPicker) State() State {
	return p.state
}

func (p *staticPicker) Pick(PickOptions) (*PickResult, error) {
	cause := p.cause
	if cause == nil {
		cause = ErrNoReadySubchannel
	}
	return nil, &PickError{State: p.state, Cause: cause}
}

// PickerSink receives every newly published Picker.
type PickerSink func(Picker)

type pickerBroker struct {
	mu      sync.RWMutex
	current Picker
	sink    PickerSink
}

func (b *pickerBroker) publish(picker Picker) {
	b.mu.Lock()
	b.current = picker
	sink := b.sink
	b.mu.Unlock()

	if sink != nil {
		sink(picker)
	}
}

func (b *pickerBroker) setSink(sink PickerSink) {
	b.mu.Lock()
	b.sink = sink
	current := b.current
	b.mu.Unlock()

	if sink != nil && current != nil {
		sink(current)
	}
}

func (b *pickerBroker) currentPicker() Picker {
	b.mu.RLock()
	defer b.mu.RUnlock()
	return b.current
}

// Balancer is implemented by PickFirst and RoundRobin policies.
type Balancer interface {
	UpdateAddresses(addresses []Address) error
	Picker() Picker
	Close() error
	SetPickerSink(sink PickerSink)
}
