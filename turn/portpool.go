package turn

import (
	"crypto/rand"
	"encoding/hex"
	"errors"
	"sync"
)

// ErrPoolExhausted is returned when no relayed port can be assigned.
var ErrPoolExhausted = errors.New("turn: relayed port pool exhausted")

// reservation records the companion port produced by an EVEN-PORT Allocate.
// The first allocation takes the even port; the reserved odd port is claimed
// later through RESERVATION-TOKEN (RFC 8656 §6.2).
type reservation struct {
	evenPort int
	oddPort  int
	owner    string
}

// PortPool hands out relay ports and implements even/adjacent-port
// reservations. It is safe for concurrent use.
type PortPool struct {
	mu       sync.Mutex
	min, max int
	used     map[int]bool
	tokens   map[string]*reservation
}

// NewPortPool creates a pool covering inclusive range [minPort, maxPort].
func NewPortPool(minPort, maxPort int) *PortPool {
	return &PortPool{
		min:    minPort,
		max:    maxPort,
		used:   make(map[int]bool),
		tokens: make(map[string]*reservation),
	}
}

// Allocate returns an arbitrary free port.
func (p *PortPool) Allocate() (int, error) {
	p.mu.Lock()
	defer p.mu.Unlock()
	for port := p.min; port <= p.max; port++ {
		if !p.used[port] {
			p.used[port] = true
			return port, nil
		}
	}
	return 0, ErrPoolExhausted
}

// AllocateEvenPair reserves an even port and its adjacent odd port, returning
// the even port plus an opaque token required to claim the odd one.
func (p *PortPool) AllocateEvenPair(owner string) (evenPort int, token []byte, err error) {
	p.mu.Lock()
	defer p.mu.Unlock()
	evens := p.min
	if evens%2 != 0 {
		evens++
	}
	for even := evens; even+1 <= p.max; even += 2 {
		if p.used[even] || p.used[even+1] {
			continue
		}
		raw := make([]byte, 8)
		if _, err = rand.Read(raw); err != nil {
			return 0, nil, err
		}
		tok := hex.EncodeToString(raw)
		p.used[even] = true
		p.used[even+1] = true
		p.tokens[tok] = &reservation{evenPort: even, oddPort: even + 1, owner: owner}
		return even, []byte(tok), nil
	}
	return 0, nil, ErrPoolExhausted
}

// ConsumeReservation claims the odd port held behind a token. The caller must
// present the same owner username that created the reservation.
func (p *PortPool) ConsumeReservation(token []byte, owner string) (int, error) {
	p.mu.Lock()
	defer p.mu.Unlock()
	res, ok := p.tokens[string(token)]
	if !ok {
		return 0, errors.New("turn: unknown reservation token")
	}
	if res.owner != owner {
		return 0, errors.New("turn: reservation token belongs to another user")
	}
	odd := res.oddPort
	delete(p.tokens, string(token))
	return odd, nil
}

// Release returns a port to the pool. Outstanding reservations referencing
// the port are dropped as well.
func (p *PortPool) Release(port int) {
	p.mu.Lock()
	defer p.mu.Unlock()
	delete(p.used, port)
	for tok, res := range p.tokens {
		if res.evenPort == port || res.oddPort == port {
			delete(p.used, res.oddPort)
			delete(p.tokens, tok)
		}
	}
}

// DropReservation releases an unclaimed token without freeing the already
// allocated even port.
func (p *PortPool) DropReservation(token []byte) {
	p.mu.Lock()
	defer p.mu.Unlock()
	if res, ok := p.tokens[string(token)]; ok {
		delete(p.used, res.oddPort)
		delete(p.tokens, string(token))
	}
}

// UsedCount reports how many ports are currently checked out (tests).
func (p *PortPool) UsedCount() int {
	p.mu.Lock()
	defer p.mu.Unlock()
	return len(p.used)
}
