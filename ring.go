package boundedhash

import (
	"fmt"
	"math/big"
	"sort"
)

// RingEntry is one weighted virtual-node token on the hash ring.
type RingEntry struct {
	Token  uint64
	NodeID NodeID
	Node   *Node
}

// Ring is an immutable sorted consistent-hash snapshot. A Router atomically
// swaps a new Ring after topology changes; read paths never take a topology
// lock while traversing it.
type Ring struct {
	Generation     uint64
	Entries        []RingEntry
	TotalWeight    float64
	TotalWeightRat *big.Rat

	virtualCounts map[NodeID]int
}

// BuildRing constructs a ring from configuration snapshots. It is useful for
// offline migration comparisons and tests; runtime Routers build equivalent
// rings with live Node counters attached.
func BuildRing(configs []NodeConfig, options ...Option) (*Ring, error) {
	cfg := DefaultConfig()
	for _, option := range options {
		option(&cfg)
	}
	if err := validateConfig(&cfg); err != nil {
		return nil, err
	}

	nodes := make([]*Node, 0, len(configs))
	for _, raw := range configs {
		normalized, err := normalizeNodeConfig(raw, cfg.VirtualNodesPerWeight)
		if err != nil {
			return nil, err
		}
		weightRat, ok := ratFromFloat(normalized.Weight)
		if !ok {
			return nil, fmt.Errorf("%w: invalid weight %v", ErrInvalidConfig, normalized.Weight)
		}
		nodes = append(nodes, &Node{config: normalized, weightRat: weightRat})
	}
	return buildRing(nodes, cfg.VirtualNodesPerWeight, 0), nil
}

func buildRing(nodes []*Node, virtualNodesPerWeight int, generation uint64) *Ring {
	entries := make([]RingEntry, 0)
	totalWeight := 0.0
	totalWeightRat := new(big.Rat)
	virtualCounts := make(map[NodeID]int, len(nodes))

	for _, node := range nodes {
		weight := node.config.Weight
		totalWeight += weight
		totalWeightRat.Add(totalWeightRat, node.weightRat)

		count := virtualNodeCount(weight, virtualNodesPerWeight)
		virtualCounts[node.ID()] = count
		for replica := 0; replica < count; replica++ {
			entries = append(entries, RingEntry{
				Token:  virtualNodeToken(node.ID(), replica),
				NodeID: node.ID(),
				Node:   node,
			})
		}
	}

	sort.Slice(entries, func(i, j int) bool {
		if entries[i].Token != entries[j].Token {
			return entries[i].Token < entries[j].Token
		}
		if entries[i].NodeID != entries[j].NodeID {
			return entries[i].NodeID < entries[j].NodeID
		}
		return false
	})

	return &Ring{
		Generation:     generation,
		Entries:        entries,
		TotalWeight:    totalWeight,
		TotalWeightRat: totalWeightRat,
		virtualCounts:  virtualCounts,
	}
}

// StartIndex returns the first ring index whose token is at or after key's
// hash. If the key hash is past the last token, the ring wraps to zero.
func (r *Ring) StartIndex(key string) int {
	if r == nil || len(r.Entries) == 0 {
		return 0
	}
	token := keyToken(key)
	index := sort.Search(len(r.Entries), func(i int) bool {
		return r.Entries[i].Token >= token
	})
	if index == len(r.Entries) {
		return 0
	}
	return index
}

// PrimaryID returns the clockwise-first physical node for key without load
// aware overflow.
func (r *Ring) PrimaryID(key string) NodeID {
	if r == nil || len(r.Entries) == 0 {
		return ""
	}
	return r.Entries[r.StartIndex(key)].NodeID
}

// Primary returns the live node attached to the clockwise-first token.
func (r *Ring) Primary(key string) *Node {
	if r == nil || len(r.Entries) == 0 {
		return nil
	}
	return r.Entries[r.StartIndex(key)].Node
}

// VirtualNodeCount returns the number of tokens assigned to a node.
func (r *Ring) VirtualNodeCount(id NodeID) int {
	if r == nil {
		return 0
	}
	return r.virtualCounts[id]
}
