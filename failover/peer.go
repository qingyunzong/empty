package failover

import (
	"context"
	"errors"
	"fmt"
	"net/netip"
	"sync"
	"time"
)

// Failover relationship states (draft-ietf-dhc-failover, section 5 states).
type State uint8

const (
	StateNormal State = iota
	StateCommInterrupted
	StatePartnerDown
	StateRecover
	StateRecoverWait
)

func (s State) String() string {
	switch s {
	case StateNormal:
		return "NORMAL"
	case StateCommInterrupted:
		return "COMMUNICATIONS-INTERRUPTED"
	case StatePartnerDown:
		return "PARTNER-DOWN"
	case StateRecover:
		return "RECOVER"
	case StateRecoverWait:
		return "RECOVER-WAIT"
	default:
		return "UNKNOWN"
	}
}

// ErrInvalidTransition is returned when a requested failover state change is
// not legal from the current state.
var ErrInvalidTransition = errors.New("failover: invalid state transition")

func transitionErr(from, to State) error {
	return fmt.Errorf("%w: %s -> %s", ErrInvalidTransition, from, to)
}

// Failover message types exchanged between peers. Only the lease
// synchronization subset needed by the embedded control plane is modeled.
type MessageType uint8

const (
	MsgBNDUPD MessageType = iota + 1
	MsgBNDACK
	MsgBNDNAK
)

// LeaseInfo is the transport representation of a lease record.
type LeaseInfo struct {
	IP       netip.Addr
	ClientID string
	HwAddr   string
	State    LeaseState
	Subnet   netip.Prefix
	Start    time.Time
	Expire   time.Time
	Bound    bool
}

// Message is one failover protocol PDU.
type Message struct {
	Type  MessageType
	Lease LeaseInfo
	Error string
}

// Transport abstracts the peer connection so the engine can run over real
// TCP/TLS or an in-memory channel in tests.
type Transport interface {
	Send(msg Message) error
	Recv() <-chan Message
	Close() error
}

// LeaseApplier is notified about BNDUPD records received from the peer.
type LeaseApplier interface {
	ApplyLease(info LeaseInfo)
}

// Config parameterizes a failover peer.
type Config struct {
	Name  string
	Role  Role
	MCLT  time.Duration
	Store Store
	Clock Clock
}

// Peer is one node of the dual-active relationship.
type Peer struct {
	cfg Config

	mu            sync.Mutex
	state         State
	partnerDownAt time.Time
	lastNAK       string
	inFlight      int

	transport Transport
	applier   LeaseApplier
	closeOnce sync.Once
	done      chan struct{}
	wg        sync.WaitGroup
}

// NewPeer constructs a peer. Start binds its transport and launches the
// receive loop.
func NewPeer(cfg Config) *Peer {
	if cfg.Clock == nil {
		cfg.Clock = wallClock{}
	}
	if cfg.Store == nil {
		cfg.Store = NewMemoryStore()
	}
	return &Peer{
		cfg:  cfg,
		done: make(chan struct{}),
	}
}

// Start attaches the transport (and optional applier) and begins processing
// failover messages.
func (p *Peer) Start(transport Transport, applier LeaseApplier) {
	p.transport = transport
	p.applier = applier
	p.wg.Add(1)
	go p.run()
}

func (p *Peer) run() {
	defer p.wg.Done()
	ch := p.transport.Recv()
	for {
		select {
		case <-p.done:
			return
		case msg, ok := <-ch:
			if !ok {
				return
			}
			p.handle(msg)
		}
	}
}

func (p *Peer) handle(msg Message) {
	switch msg.Type {
	case MsgBNDUPD:
		p.ApplyLease(msg.Lease)
		if err := p.transport.Send(Message{Type: MsgBNDACK, Lease: msg.Lease}); err != nil {
			// Peer vanished: keep the applied lease, skip the acknowledgement.
			return
		}
	case MsgBNDACK:
		p.mu.Lock()
		if p.inFlight > 0 {
			p.inFlight--
		}
		p.mu.Unlock()
	case MsgBNDNAK:
		p.mu.Lock()
		if p.inFlight > 0 {
			p.inFlight--
		}
		p.lastNAK = msg.Error
		p.mu.Unlock()
	}
}

// ApplyLease upserts a peer-advertised lease while preserving the local pool
// ownership metadata.
func (p *Peer) ApplyLease(info LeaseInfo) {
	lease, ok := p.cfg.Store.Get(info.IP)
	if !ok {
		lease = Lease{IP: info.IP, Subnet: info.Subnet}
	}
	lease.ClientID = info.ClientID
	lease.HwAddr = info.HwAddr
	lease.State = info.State
	lease.IAStartTime = info.Start
	lease.IAExpire = info.Expire
	lease.Bound = info.Bound
	lease.UpdatedAt = p.Now()
	if info.Subnet.IsValid() {
		lease.Subnet = info.Subnet
	}
	p.cfg.Store.Put(lease)
	if p.applier != nil && p.applier != p {
		p.applier.ApplyLease(info)
	}
}

// Close stops the receive loop and closes the transport.
func (p *Peer) Close() error {
	var err error
	p.closeOnce.Do(func() {
		close(p.done)
		if p.transport != nil {
			err = p.transport.Close()
		}
	})
	p.wg.Wait()
	return err
}

// Name returns the configured relationship node name.
func (p *Peer) Name() string { return p.cfg.Name }

// Role returns the local failover role.
func (p *Peer) Role() Role { return p.cfg.Role }

// Store returns the lease database backing this peer.
func (p *Peer) Store() Store { return p.cfg.Store }

// MCLT returns the configured Maximum Client Lead Time.
func (p *Peer) MCLT() time.Duration { return p.cfg.MCLT }

// Now returns the current time from the injected clock.
func (p *Peer) Now() time.Time { return p.cfg.Clock.Now() }

// State returns the current failover state.
func (p *Peer) State() State {
	p.mu.Lock()
	defer p.mu.Unlock()
	return p.state
}

// PartnerDownElapsed reports how long the node has been in PARTNER-DOWN.
func (p *Peer) PartnerDownElapsed() time.Duration {
	p.mu.Lock()
	defer p.mu.Unlock()
	if p.state != StatePartnerDown {
		return 0
	}
	return p.cfg.Clock.Now().Sub(p.partnerDownAt)
}

// ContactLost moves NORMAL into COMMUNICATIONS-INTERRUPTED. Local FREE leases
// remain available; the partner BACKUP slice stays untouched.
func (p *Peer) ContactLost() error {
	p.mu.Lock()
	defer p.mu.Unlock()
	if p.state != StateNormal {
		return transitionErr(p.state, StateCommInterrupted)
	}
	p.state = StateCommInterrupted
	return nil
}

// EnterPartnerDown is only legal after communications were lost. It starts the
// MCLT safety window; partner addresses remain locked until it elapses.
func (p *Peer) EnterPartnerDown() error {
	p.mu.Lock()
	defer p.mu.Unlock()
	if p.state != StateCommInterrupted {
		return transitionErr(p.state, StatePartnerDown)
	}
	p.state = StatePartnerDown
	p.partnerDownAt = p.cfg.Clock.Now()
	return nil
}

// BeginRecovery enters RECOVER after contact with the partner is restored.
func (p *Peer) BeginRecovery() error {
	p.mu.Lock()
	defer p.mu.Unlock()
	switch p.state {
	case StateNormal, StateCommInterrupted, StatePartnerDown:
		p.state = StateRecover
		return nil
	default:
		return transitionErr(p.state, StateRecover)
	}
}

// RecoveryComplete moves RECOVER into RECOVER-WAIT while the MCLT interval
// drains.
func (p *Peer) RecoveryComplete() error {
	p.mu.Lock()
	defer p.mu.Unlock()
	if p.state != StateRecover {
		return transitionErr(p.state, StateRecoverWait)
	}
	p.state = StateRecoverWait
	return nil
}

// FinishRecoverWait returns the node to NORMAL after reconciliation.
func (p *Peer) FinishRecoverWait() error {
	p.mu.Lock()
	defer p.mu.Unlock()
	if p.state != StateRecoverWait {
		return transitionErr(p.state, StateNormal)
	}
	p.state = StateNormal
	return nil
}

// mcltElapsed must be called under p.mu.
func (p *Peer) mcltElapsed() bool {
	return p.cfg.Clock.Now().Sub(p.partnerDownAt) >= p.cfg.MCLT
}

// CanAllocate decides whether a candidate lease may be handed to a client in
// the current failover state. It enforces the split-pool ownership and the
// PARTNER-DOWN MCLT safety window.
func (p *Peer) CanAllocate(lease Lease) bool {
	p.mu.Lock()
	state := p.state
	elapsed := p.mcltElapsed()
	p.mu.Unlock()

	switch lease.State {
	case StateFree:
		// Locally owned FREE addresses are usable in every operational state.
		return lease.Owner == p.cfg.Role
	case StateBackup:
		// Partner-owned slice. Only takeable in PARTNER-DOWN, and only after
		// the MCLT window proves every partner-granted lead lease has expired.
		if state != StatePartnerDown {
			return false
		}
		return elapsed
	case StateExpired, StateReleased:
		if lease.Owner == p.cfg.Role {
			return true
		}
		if state == StatePartnerDown && elapsed {
			return true
		}
		if state == StateRecover {
			return true
		}
		return false
	case StateAllocated, StateOffered, StateAbandoned:
		return false
	default:
		return false
	}
}

// GrantTTL clamps a requested lease lifetime to the MCLT lead time for new
// leases the partner has not acknowledged. Once a binding has been confirmed
// (bound == true) the full lifetime may be granted on renewal.
func (p *Peer) GrantTTL(desired time.Duration, bound bool) time.Duration {
	if bound {
		return desired
	}
	if desired > p.cfg.MCLT || desired <= 0 {
		return p.cfg.MCLT
	}
	return desired
}

// SendBindingUpdate asynchronously pushes a lease change to the partner as a
// BNDUPD. The corresponding BNDACK/BNDNAK is consumed by the receive loop.
func (p *Peer) SendBindingUpdate(info LeaseInfo) error {
	if p.transport == nil {
		return errors.New("failover: transport not started")
	}
	p.mu.Lock()
	p.inFlight++
	p.mu.Unlock()
	if err := p.transport.Send(Message{Type: MsgBNDUPD, Lease: info}); err != nil {
		p.mu.Lock()
		if p.inFlight > 0 {
			p.inFlight--
		}
		p.mu.Unlock()
		return err
	}
	return nil
}

// InFlight returns the number of unacknowledged BNDUPD messages.
func (p *Peer) InFlight() int {
	p.mu.Lock()
	defer p.mu.Unlock()
	return p.inFlight
}

// LastNAK returns the most recent BNDNAK reason, if any.
func (p *Peer) LastNAK() string {
	p.mu.Lock()
	defer p.mu.Unlock()
	return p.lastNAK
}

// WaitIdle blocks until every outstanding BNDUPD has been acknowledged or the
// context expires.
func (p *Peer) WaitIdle(ctx context.Context) error {
	ticker := time.NewTicker(2 * time.Millisecond)
	defer ticker.Stop()
	for {
		select {
		case <-ctx.Done():
			return ctx.Err()
		case <-ticker.C:
			p.mu.Lock()
			idle := p.inFlight == 0
			p.mu.Unlock()
			if idle {
				return nil
			}
		}
	}
}

// AsLeaseInfo converts a stored lease into a transport record.
func AsLeaseInfo(lease Lease) LeaseInfo {
	return LeaseInfo{
		IP:       lease.IP,
		ClientID: lease.ClientID,
		HwAddr:   lease.HwAddr,
		State:    lease.State,
		Subnet:   lease.Subnet,
		Start:    lease.IAStartTime,
		Expire:   lease.IAExpire,
		Bound:    lease.Bound,
	}
}
