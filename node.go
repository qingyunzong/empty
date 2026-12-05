package boundedhash

import (
	"math/big"
	"sync/atomic"
)

// Node is a physical backend in the routing ring. Configuration is immutable
// after creation; load and lifecycle flags are updated atomically.
type Node struct {
	config    NodeConfig
	weightRat *big.Rat
	load      atomic.Int64
	draining  atomic.Bool
	removed   atomic.Bool
}

// ID returns the stable physical node identifier.
func (n *Node) ID() NodeID { return n.config.ID }

// Zone returns the node's zone failure domain.
func (n *Node) Zone() Zone { return n.config.Zone }

// Rack returns the node's rack failure domain.
func (n *Node) Rack() Rack { return n.config.Rack }

// Weight returns the configured heterogeneous weight.
func (n *Node) Weight() float64 { return n.config.Weight }

// Config returns a copy of the immutable node configuration.
func (n *Node) Config() NodeConfig { return n.config }

// Load returns the current in-flight reservation count.
func (n *Node) Load() int64 { return n.load.Load() }

// Draining reports whether the node refuses new reservations.
func (n *Node) Draining() bool { return n.draining.Load() }

// Removed reports whether the node has been removed from the active ring.
func (n *Node) Removed() bool { return n.removed.Load() }

func (n *Node) accepting() bool {
	return !n.removed.Load() && !n.draining.Load()
}

// NodeStat is a point-in-time snapshot of one node's routing state.
type NodeStat struct {
	ID           NodeID
	Zone         Zone
	Rack         Rack
	Weight       float64
	Load         int64
	Capacity     int64
	Draining     bool
	Removed      bool
	VirtualNodes int
}
