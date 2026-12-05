package failover

import (
	"sync"
	"time"
)

// memTransport is a bidirectional in-memory channel transport. Each side has
// an outbound queue that feeds the peer's receive channel.
type memTransport struct {
	out     chan<- Message
	in      <-chan Message
	mu      sync.Mutex
	closed  bool
	closeMu sync.Once
}

func newMemPair(buf int) (*memTransport, *memTransport) {
	aToB := make(chan Message, buf)
	bToA := make(chan Message, buf)
	a := &memTransport{out: aToB, in: bToA}
	b := &memTransport{out: bToA, in: aToB}
	return a, b
}

func (t *memTransport) Send(msg Message) error {
	t.mu.Lock()
	defer t.mu.Unlock()
	if t.closed {
		return errTransportClosed
	}
	select {
	case t.out <- msg:
		return nil
	default:
		// Drop-and-fail rather than block the DHCP worker; the caller decides
		// whether to retry the BNDUPD.
		return errTransportFull
	}
}

func (t *memTransport) Recv() <-chan Message { return t.in }

func (t *memTransport) Close() error {
	t.closeMu.Do(func() {
		t.mu.Lock()
		t.closed = true
		t.mu.Unlock()
		close(t.out)
	})
	return nil
}

// errTransportFull is package-private; callers see it via errors.Is.
type transportError string

func (e transportError) Error() string { return string(e) }

const errTransportFull transportError = "failover: transport queue full"

// errTransportClosed is returned after the peer connection is shut down.
const errTransportClosed transportError = "failover: transport closed"

// IsTransportFull reports whether a BNDUPD failed because the peer queue was
// saturated.
func IsTransportFull(err error) bool { return err == errTransportFull }

// IsTransportClosed reports whether a send failed because the peer is gone.
func IsTransportClosed(err error) bool { return err == errTransportClosed }

// HAPair bundles the two peers of one failover relationship.
type HAPair struct {
	Primary   *Peer
	Secondary *Peer
}

// NewHAPair builds two connected peers sharing the given MCLT and clock. The
// supplied stores should already contain identically split pools.
func NewHAPair(name string, mclt time.Duration, primaryStore, secondaryStore Store, clock Clock, queueDepth int) *HAPair {
	if clock == nil {
		clock = wallClock{}
	}
	primary := NewPeer(Config{
		Name:  name + "-primary",
		Role:  RolePrimary,
		MCLT:  mclt,
		Store: primaryStore,
		Clock: clock,
	})
	secondary := NewPeer(Config{
		Name:  name + "-secondary",
		Role:  RoleSecondary,
		MCLT:  mclt,
		Store: secondaryStore,
		Clock: clock,
	})
	tA, tB := newMemPair(queueDepth)
	primary.Start(tA, nil)
	secondary.Start(tB, nil)
	return &HAPair{Primary: primary, Secondary: secondary}
}

// Close shuts down both peers.
func (p *HAPair) Close() error {
	errA := p.Primary.Close()
	errB := p.Secondary.Close()
	if errA != nil {
		return errA
	}
	return errB
}
