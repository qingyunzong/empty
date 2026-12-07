package chaosguard

import (
	"fmt"
	"sort"
)

// ProtectedEntity describes a node or dependency edge that must never be
// faulted. Edge protection matches the same endpoint semantics as TargetEdge.
type ProtectedEntity struct {
	Kind   TargetKind
	NodeID string
	EdgeTo string
	EdgeID string
	Reason string
}

// ProtectedHit records one blacklist violation discovered during admission.
type ProtectedHit struct {
	Target Target
	Reason string
}

func (t *Topology) matchProtected(target Target, p ProtectedEntity) bool {
	if target.Kind != p.Kind {
		return false
	}
	switch p.Kind {
	case TargetNode:
		return target.NodeID == p.NodeID
	case TargetAvailabilityZone:
		return target.NodeID == p.NodeID
	case TargetEdge:
		if p.EdgeID != "" || target.EdgeID != "" {
			return target.EdgeID == p.EdgeID && p.EdgeID != ""
		}
		return target.NodeID == p.NodeID && target.EdgeTo == p.EdgeTo
	default:
		return false
	}
}

// CheckProtected returns deterministic, target-ordered blacklist hits. An
// empty result means every target is allowed.
func (t *Topology) CheckProtected(targets []Target, protected []ProtectedEntity) ([]ProtectedHit, error) {
	var hits []ProtectedHit
	for _, target := range targets {
		switch target.Kind {
		case TargetNode:
			if _, ok := t.nodes[target.NodeID]; !ok {
				return nil, fmt.Errorf("chaosguard: unknown node target %q", target.NodeID)
			}
		case TargetAvailabilityZone:
			known := false
			for _, id := range t.nodeIDs {
				if t.nodes[id].AZ == target.NodeID {
					known = true
					break
				}
			}
			if !known {
				return nil, fmt.Errorf("chaosguard: unknown availability zone target %q", target.NodeID)
			}
		case TargetEdge:
			if _, ok := t.findEdge(target); !ok {
				return nil, fmt.Errorf("chaosguard: unknown edge target from %q to %q", target.NodeID, target.EdgeTo)
			}
		default:
			return nil, fmt.Errorf("chaosguard: unknown target kind %d", target.Kind)
		}
		for _, p := range protected {
			if t.matchProtected(target, p) {
				hits = append(hits, ProtectedHit{Target: target, Reason: p.Reason})
			}
		}
	}
	sort.SliceStable(hits, func(i, j int) bool {
		a, b := hits[i].Target, hits[j].Target
		if a.Kind != b.Kind {
			return a.Kind < b.Kind
		}
		if a.NodeID != b.NodeID {
			return a.NodeID < b.NodeID
		}
		if a.EdgeTo != b.EdgeTo {
			return a.EdgeTo < b.EdgeTo
		}
		return a.EdgeID < b.EdgeID
	})
	return hits, nil
}
