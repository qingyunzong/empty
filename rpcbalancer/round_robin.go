package rpcbalancer

import (
	"sync"
	"sync/atomic"
)

// RoundRobin spreads Picks atomically across the current READY Subchannel set.
type RoundRobin struct {
	broker  pickerBroker
	config  Config
	counter atomic.Uint64

	updateMutex sync.Mutex
	mu          sync.Mutex
	addresses   []Address
	subchannels map[Address]*Subchannel
	closed      bool
	closeOnce   sync.Once
}

// NewRoundRobin creates a RoundRobin policy and starts all address channels.
func NewRoundRobin(addresses []Address, options ...Option) *RoundRobin {
	config := applyOptions(DefaultConfig(), options...)
	return NewRoundRobinWithConfig(addresses, config)
}

// NewRoundRobinWithConfig creates a RoundRobin policy with resolved config.
func NewRoundRobinWithConfig(addresses []Address, config Config) *RoundRobin {
	config = config.withDefaults()
	normalized, err := normalizeAddresses(addresses)
	if err != nil {
		normalized = nil
	}

	policy := &RoundRobin{
		config:      config,
		addresses:   normalized,
		subchannels: make(map[Address]*Subchannel),
	}

	next, _, added := reconcileSubchannels(policy.subchannels, normalized, config, policy.handleState)
	policy.subchannels = next

	policy.mu.Lock()
	picker := policy.buildPickerLocked()
	policy.mu.Unlock()
	policy.broker.publish(picker)

	for _, subchannel := range added {
		subchannel.Start()
	}
	return policy
}

// Picker returns the latest immutable snapshot.
func (p *RoundRobin) Picker() Picker {
	return p.broker.currentPicker()
}

// SetPickerSink installs the ClientConn picker publisher.
func (p *RoundRobin) SetPickerSink(sink PickerSink) {
	p.broker.setSink(sink)
}

// UpdateAddresses preserves live common Subchannels and gracefully shuts only
// Subchannels whose addresses were removed.
func (p *RoundRobin) UpdateAddresses(addresses []Address) error {
	normalized, err := normalizeAddresses(addresses)
	if err != nil {
		return err
	}

	p.updateMutex.Lock()
	defer p.updateMutex.Unlock()

	p.mu.Lock()
	if p.closed {
		p.mu.Unlock()
		return ErrClientClosed
	}

	next, removed, added := reconcileSubchannels(p.subchannels, normalized, p.config, p.handleState)
	p.subchannels = next
	p.addresses = normalized
	picker := p.buildPickerLocked()
	p.mu.Unlock()

	p.broker.publish(picker)

	for _, subchannel := range added {
		subchannel.Start()
	}
	gracefulShutdownSubchannels(removed, p.config.GracefulShutdownTimeout)
	return nil
}

// Close hard-closes every owned Subchannel.
func (p *RoundRobin) Close() error {
	p.closeOnce.Do(func() {
		p.mu.Lock()
		p.closed = true
		subchannels := make([]*Subchannel, 0, len(p.subchannels))
		for _, subchannel := range p.subchannels {
			subchannels = append(subchannels, subchannel)
		}
		p.mu.Unlock()

		for _, subchannel := range subchannels {
			_ = subchannel.Close()
		}
		p.broker.publish(&staticPicker{state: StateShutdown, cause: ErrClientClosed})
	})
	return nil
}

func (p *RoundRobin) handleState(*Subchannel, State) {
	p.publishCurrent()
}

func (p *RoundRobin) publishCurrent() {
	p.mu.Lock()
	picker := p.buildPickerLocked()
	p.mu.Unlock()
	p.broker.publish(picker)
}

func (p *RoundRobin) buildPickerLocked() Picker {
	ready := make([]*Subchannel, 0, len(p.addresses))
	states := make([]State, 0, len(p.addresses))

	for _, address := range p.addresses {
		subchannel := p.subchannels[address]
		if subchannel == nil {
			states = append(states, StateIdle)
			continue
		}
		state := subchannel.State()
		states = append(states, state)
		if state == StateReady {
			ready = append(ready, subchannel)
		}
	}

	aggregate := AggregateStates(states...)
	if len(ready) > 0 {
		aggregate = StateReady
	}

	return &snapshotPicker{
		state:   aggregate,
		ready:   ready,
		counter: &p.counter,
	}
}
