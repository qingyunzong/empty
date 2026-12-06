package rpcbalancer

import (
	"context"
	"sync"
	"time"
)

// PickFirst implements deterministic first-ready pinning with staggered
// Happy Eyeballs-style attempts across the ordered address list.
type PickFirst struct {
	broker pickerBroker
	config Config

	updateMutex sync.Mutex
	mu          sync.Mutex
	addresses   []Address
	subchannels map[Address]*Subchannel
	pinned      Address
	pinnedSC    *Subchannel

	rootContext   context.Context
	rootCancel    context.CancelFunc
	attemptCancel context.CancelFunc
	closed        bool
	closeOnce     sync.Once
}

// NewPickFirst creates a PickFirst policy.
func NewPickFirst(addresses []Address, options ...Option) *PickFirst {
	config := applyOptions(DefaultConfig(), options...)
	return NewPickFirstWithConfig(addresses, config)
}

// NewPickFirstWithConfig creates a PickFirst policy with an already resolved
// configuration.
func NewPickFirstWithConfig(addresses []Address, config Config) *PickFirst {
	config = config.withDefaults()
	normalized, err := normalizeAddresses(addresses)
	if err != nil {
		normalized = nil
	}

	rootContext, rootCancel := context.WithCancel(context.Background())
	policy := &PickFirst{
		config:      config,
		addresses:   normalized,
		subchannels: make(map[Address]*Subchannel),
		rootContext: rootContext,
		rootCancel:  rootCancel,
	}

	next, _, added := reconcileSubchannels(policy.subchannels, normalized, config, policy.handleState)
	policy.subchannels = next
	_ = added

	policy.mu.Lock()
	picker := policy.buildPickerLocked()
	policy.mu.Unlock()
	policy.broker.publish(picker)
	policy.kickAttempts()
	return policy
}

// Picker returns the latest immutable snapshot.
func (p *PickFirst) Picker() Picker {
	return p.broker.currentPicker()
}

// SetPickerSink installs the ClientConn picker publisher.
func (p *PickFirst) SetPickerSink(sink PickerSink) {
	p.broker.setSink(sink)
}

// UpdateAddresses reconciles the ordered address list while retaining live
// Subchannels for addresses that still exist.
func (p *PickFirst) UpdateAddresses(addresses []Address) error {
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

	next, removed, _ := reconcileSubchannels(p.subchannels, normalized, p.config, p.handleState)
	p.subchannels = next
	p.addresses = normalized

	pinRetained := p.pinned != "" && containsAddress(normalized, p.pinned)
	if !pinRetained {
		p.pinned = ""
		p.pinnedSC = nil
	}
	p.cancelAttemptsLocked()
	picker := p.buildPickerLocked()
	p.mu.Unlock()

	p.broker.publish(picker)
	gracefulShutdownSubchannels(removed, p.config.GracefulShutdownTimeout)

	if !pinRetained {
		p.kickAttempts()
	}
	return nil
}

// Close stops attempts and hard-closes all owned Subchannels.
func (p *PickFirst) Close() error {
	p.closeOnce.Do(func() {
		p.mu.Lock()
		p.closed = true
		p.cancelAttemptsLocked()
		p.rootCancel()
		subchannels := make([]*Subchannel, 0, len(p.subchannels))
		for _, subchannel := range p.subchannels {
			subchannels = append(subchannels, subchannel)
		}
		p.pinned = ""
		p.pinnedSC = nil
		p.mu.Unlock()

		for _, subchannel := range subchannels {
			_ = subchannel.Close()
		}
		p.broker.publish(&staticPicker{state: StateShutdown, cause: ErrClientClosed})
	})
	return nil
}

func (p *PickFirst) handleState(subchannel *Subchannel, effective State) {
	p.mu.Lock()
	if p.closed {
		p.mu.Unlock()
		return
	}

	address := subchannel.Address()
	restartAttempts := false
	if effective == StateReady {
		if p.pinned == "" {
			p.pinned = address
			p.pinnedSC = subchannel
			p.cancelAttemptsLocked()
		}
	} else if p.pinned == address {
		p.pinned = ""
		p.pinnedSC = nil
		restartAttempts = true
	}

	picker := p.buildPickerLocked()
	pinned := p.pinned
	p.mu.Unlock()

	p.broker.publish(picker)

	if effective == StateReady && pinned != "" {
		p.shutdownOtherCandidates(pinned)
	}
	if restartAttempts {
		p.replaceShutdownCandidatesAndKick()
	}
}

func (p *PickFirst) shutdownOtherCandidates(pinned Address) {
	p.mu.Lock()
	losers := make([]*Subchannel, 0)
	for address, subchannel := range p.subchannels {
		if address != pinned {
			losers = append(losers, subchannel)
		}
	}
	p.mu.Unlock()

	gracefulShutdownSubchannels(losers, p.config.GracefulShutdownTimeout)
}

func (p *PickFirst) replaceShutdownCandidatesAndKick() {
	p.mu.Lock()
	if p.closed {
		p.mu.Unlock()
		return
	}
	replaced := false
	for _, address := range p.addresses {
		existing := p.subchannels[address]
		if existing != nil && existing.State() != StateShutdown {
			continue
		}
		fresh := NewSubchannel(SubchannelConfig{Address: address, Config: p.config})
		fresh.Subscribe(p.handleState)
		p.subchannels[address] = fresh
		replaced = true
	}
	picker := p.buildPickerLocked()
	p.mu.Unlock()

	if replaced {
		p.broker.publish(picker)
	}
	p.kickAttempts()
}

func (p *PickFirst) kickAttempts() {
	p.mu.Lock()
	if p.closed {
		p.mu.Unlock()
		return
	}
	p.cancelAttemptsLocked()
	attemptContext, cancel := context.WithCancel(p.rootContext)
	p.attemptCancel = cancel
	addresses := append([]Address(nil), p.addresses...)
	p.mu.Unlock()

	go p.attemptLoop(attemptContext, addresses)
}

func (p *PickFirst) cancelAttemptsLocked() {
	if p.attemptCancel != nil {
		p.attemptCancel()
		p.attemptCancel = nil
	}
}

func (p *PickFirst) attemptLoop(ctx context.Context, addresses []Address) {
	for index, address := range addresses {
		if index > 0 {
			timer := time.NewTimer(p.config.HappyEyeballsDelay)
			select {
			case <-timer.C:
			case <-ctx.Done():
				timer.Stop()
				return
			case <-p.rootContext.Done():
				timer.Stop()
				return
			}
		}

		p.mu.Lock()
		if ctx.Err() != nil || p.closed || p.pinned != "" {
			p.mu.Unlock()
			return
		}
		subchannel := p.subchannels[address]
		p.mu.Unlock()

		if subchannel != nil {
			subchannel.Start()
		}
	}
}

func (p *PickFirst) buildPickerLocked() Picker {
	if p.pinnedSC != nil {
		return &snapshotPicker{
			state: p.pinnedSC.State(),
			ready: []*Subchannel{p.pinnedSC},
		}
	}

	states := make([]State, 0, len(p.addresses))
	ready := make([]*Subchannel, 0)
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
	return &snapshotPicker{state: aggregate, ready: ready}
}
