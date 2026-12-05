package peers

import (
	"errors"
	"sync"

	"prescreen.local/ps-997a4e951a/sticktable"
)

// Mesh is an in-memory, ordered, full-mesh transport used to embed the engine
// in a single process (tests, sidecar control planes). Links can be cut and
// restored to simulate network partitions and reconnects.
type Mesh struct {
	mu      sync.Mutex
	engines map[sticktable.NodeID]*Engine
	up      map[linkKey]bool
	queued  map[sticktable.NodeID]int
}

type linkKey struct{ a, b sticktable.NodeID }

// NewMesh creates an empty in-memory transport fabric.
func NewMesh() *Mesh {
	return &Mesh{
		engines: map[sticktable.NodeID]*Engine{},
		up:      map[linkKey]bool{},
		queued:  map[sticktable.NodeID]int{},
	}
}

func linkKeyOf(a, b sticktable.NodeID) linkKey {
	if a > b {
		a, b = b, a
	}
	return linkKey{a, b}
}

// Register binds an engine to the mesh.
func (m *Mesh) Register(e *Engine) {
	m.mu.Lock()
	m.engines[e.nodeID] = e
	m.mu.Unlock()
}

// Connect marks the bidirectional link between a and b as available.
func (m *Mesh) Connect(a, b sticktable.NodeID) {
	m.mu.Lock()
	m.up[linkKeyOf(a, b)] = true
	m.mu.Unlock()
}

// Disconnect cuts the bidirectional link; queued messages are dropped.
func (m *Mesh) Disconnect(a, b sticktable.NodeID) {
	m.mu.Lock()
	delete(m.up, linkKeyOf(a, b))
	m.mu.Unlock()
}

// linkUp reports the current state of a pair's link.
func (m *Mesh) linkUp(a, b sticktable.NodeID) bool {
	m.mu.Lock()
	defer m.mu.Unlock()
	return m.up[linkKeyOf(a, b)]
}

// queuedCount reports undelivered messages addressed to node.
func (m *Mesh) queuedCount(node sticktable.NodeID) int {
	m.mu.Lock()
	defer m.mu.Unlock()
	return m.queued[node]
}

// Send implements Transport. Messages to a down link are dropped like a
// broken TCP connection; ordering is preserved on an up link via each
// engine's single inbox channel.
func (m *Mesh) Send(msg Message) error {
	m.mu.Lock()
	if !m.up[linkKeyOf(msg.From, msg.To)] {
		m.mu.Unlock()
		return ErrLinkDown
	}
	dst, ok := m.engines[msg.To]
	if !ok {
		m.mu.Unlock()
		return ErrUnknownPeer
	}
	m.queued[msg.To]++
	inbox := dst.inbox
	m.mu.Unlock()

	// Blocking delivery provides TCP-style back pressure: a burst of local
	// writes never silently drops messages when the peer's event loop is
	// momentarily saturated.
	inbox <- msg
	m.mu.Lock()
	m.queued[msg.To]--
	m.mu.Unlock()
	return nil
}

// Errors returned by the mesh transport.
var (
	ErrLinkDown    = errors.New("peers: transport link is down")
	ErrUnknownPeer = errors.New("peers: unknown destination node")
)
