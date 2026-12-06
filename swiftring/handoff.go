package swiftring

import (
	"fmt"
	"hash/fnv"
	"sort"
)

// HandoffOption configures a GetMoreNodes iterator.
type HandoffOption func(*handoffConfig)

type handoffConfig struct {
	includePrimaries bool
	conflictLevel    DomainLevel
	limit            int
}

func defaultHandoffConfig() handoffConfig {
	return handoffConfig{conflictLevel: DomainNone, limit: -1}
}

// HandoffIncludePrimaries makes the iterator also yield the primary replica
// devices (used to enumerate the complete deterministic ring chain).
func HandoffIncludePrimaries() HandoffOption {
	return func(c *handoffConfig) { c.includePrimaries = true }
}

// HandoffConflictFree enables failure-domain filtering. A candidate is
// skipped when it shares the policy tier or any deeper tier with an already
// selected node (the primary replicas plus previously accepted handoffs).
//
//	DomainRegion: require distinct regions (strongest spread);
//	DomainZone:   require distinct zones (same-region/different-zone allowed);
//	DomainServer: require distinct servers;
//	DomainDevice: only identical devices conflict (primaries already skipped).
func HandoffConflictFree(level DomainLevel) HandoffOption {
	return func(c *handoffConfig) { c.conflictLevel = level }
}

// HandoffLimit caps the number of yielded backup nodes (0 means unlimited).
func HandoffLimit(n int) HandoffOption {
	return func(c *handoffConfig) { c.limit = n }
}

// HandoffIterator walks alive devices in a deterministic per-partition hash
// order. It yields each device at most once and skips primary replicas by
// default. The zero value is not usable; obtain one from Ring.GetMoreNodes.
type HandoffIterator struct {
	ring      *Ring
	partition int
	cfg       handoffConfig

	order   []int
	pos     int
	yielded int

	primary  map[int]bool
	selected []Device

	current    Device
	hasCurrent bool
}

// handoffRank computes the stable deterministic ordering rank for a device
// relative to a partition. It mixes partition and the full topology coordinate
// so order is reproducible across processes and Go map iterations.
func handoffRank(partition int, d Device) uint64 {
	h := fnv.New64a()
	_, _ = fmt.Fprintf(h, "swiftring-handoff\x00%d\x00%d\x00%s\x00%s\x00%s\x00%s",
		partition, d.ID, d.Topology.Region, d.Topology.Zone, d.Topology.Server, d.Topology.Device)
	return splitMix64(h.Sum64())
}

// domainConflict reports whether candidate shares the policy domain or a
// deeper domain with selected. Policy indices are ordered broad->narrow
// (Region=0 ... Device=3); a shared level with index >= policy means a
// collision at or below the required separation tier.
func domainConflict(candidate, selected Topology, policy DomainLevel) bool {
	if policy == DomainNone {
		return false
	}
	shared := SharedLevel(candidate, selected)
	if shared == DomainNone {
		return false
	}
	return int(shared) >= int(policy)
}

// GetMoreNodes returns a deterministic handoff iterator for partition. The
// default iterator enumerates every alive device exactly once in stable hash
// order while skipping the partition's primary replicas; this is the full
// ring handoff chain used when a primary node is temporarily unavailable.
//
// Pass HandoffConflictFree to additionally skip devices in conflicting
// failure domains, and HandoffLimit to cap the result.
func (r *Ring) GetMoreNodes(partition int, opts ...HandoffOption) *HandoffIterator {
	cfg := defaultHandoffConfig()
	for _, opt := range opts {
		opt(&cfg)
	}

	it := &HandoffIterator{
		ring:      r,
		partition: partition,
		cfg:       cfg,
		primary:   make(map[int]bool),
	}
	for _, primary := range r.GetNodes(partition) {
		it.primary[primary.ID] = true
		it.selected = append(it.selected, primary)
	}

	alive := r.AliveDevices()
	sort.Slice(alive, func(i, j int) bool {
		rankI := handoffRank(partition, alive[i])
		rankJ := handoffRank(partition, alive[j])
		if rankI != rankJ {
			return rankI < rankJ
		}
		return alive[i].ID < alive[j].ID
	})
	it.order = make([]int, 0, len(alive))
	for _, d := range alive {
		it.order = append(it.order, d.ID)
	}
	return it
}

// Next advances to the next acceptable handoff device. It returns false when
// the chain is exhausted.
func (it *HandoffIterator) Next() bool {
	for it.pos < len(it.order) {
		if it.cfg.limit >= 0 && it.yielded >= it.cfg.limit {
			it.hasCurrent = false
			return false
		}
		id := it.order[it.pos]
		it.pos++
		d, ok := it.ring.Device(id)
		if !ok || !d.Alive() {
			continue
		}
		if !it.cfg.includePrimaries && it.primary[id] {
			continue
		}
		if it.cfg.conflictLevel != DomainNone {
			conflicts := false
			for _, chosen := range it.selected {
				if domainConflict(d.Topology, chosen.Topology, it.cfg.conflictLevel) {
					conflicts = true
					break
				}
			}
			if conflicts {
				continue
			}
		}
		it.current = d
		it.hasCurrent = true
		it.yielded++
		it.selected = append(it.selected, d)
		return true
	}
	it.hasCurrent = false
	return false
}

// Current returns the device most recently returned by Next.
func (it *HandoffIterator) Current() Device { return it.current }

// Collect drains the iterator into a slice.
func (it *HandoffIterator) Collect() []Device {
	var out []Device
	for it.Next() {
		out = append(out, it.Current())
	}
	return out
}

// GetConflictFreeHandoffs returns up to limit deterministic backup devices
// that are outside the primary replicas and outside the configured conflict
// domain relative to all already selected nodes. limit <= 0 means unlimited.
func (r *Ring) GetConflictFreeHandoffs(partition int, level DomainLevel, limit int) []Device {
	opts := []HandoffOption{HandoffConflictFree(level)}
	if limit > 0 {
		opts = append(opts, HandoffLimit(limit))
	}
	return r.GetMoreNodes(partition, opts...).Collect()
}

// GetHandoffChain returns the primary nodes followed by the full deterministic
// handoff enumeration. With the default configuration the chain covers every
// alive device exactly once.
func (r *Ring) GetHandoffChain(partition int) []Device {
	chain := r.GetNodes(partition)
	chain = append(chain, r.GetMoreNodes(partition).Collect()...)
	return chain
}
