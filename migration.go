package boundedhash

// MigrationReport quantifies exact primary-placement changes for a concrete key
// set between two immutable ring snapshots.
type MigrationReport struct {
	Keys           int
	Moved          int
	MigrationRatio float64
	ChangedKeys    []string
	OldCounts      map[NodeID]int
	NewCounts      map[NodeID]int
}

// CompareRings maps every key through before and after and reports the exact
// migration count/ratio. The key set should be representative of production
// keys for an operational migration estimate.
func CompareRings(keys []string, before, after *Ring) MigrationReport {
	report := MigrationReport{
		Keys:        len(keys),
		ChangedKeys: make([]string, 0),
		OldCounts:   make(map[NodeID]int),
		NewCounts:   make(map[NodeID]int),
	}
	if len(keys) == 0 {
		return report
	}

	for _, key := range keys {
		oldNode := before.PrimaryID(key)
		newNode := after.PrimaryID(key)
		report.OldCounts[oldNode]++
		report.NewCounts[newNode]++
		if oldNode != newNode {
			report.Moved++
			report.ChangedKeys = append(report.ChangedKeys, key)
		}
	}
	report.MigrationRatio = float64(report.Moved) / float64(report.Keys)
	return report
}

// MigrationReport compares keys against the ring currently installed in the
// router. Pass a RingSnapshot captured before AddNode/RemoveNode.
func (r *Router) MigrationReport(keys []string, previous *Ring) MigrationReport {
	return CompareRings(keys, previous, r.RingSnapshot())
}

// PreviewMigration builds a proposed ring from the current active configuration
// plus additions and minus removals, then compares it with the current ring.
// It does not mutate the router.
func (r *Router) PreviewMigration(keys []string, additions []NodeConfig, removals []NodeID) (MigrationReport, error) {
	r.topoMu.RLock()
	current := make([]NodeConfig, 0, len(r.nodes))
	removed := make(map[NodeID]struct{}, len(removals))
	for _, id := range removals {
		removed[id] = struct{}{}
	}
	for _, node := range r.nodes {
		if node.removed.Load() {
			continue
		}
		if _, ok := removed[node.ID()]; ok {
			continue
		}
		current = append(current, node.Config())
	}
	r.topoMu.RUnlock()

	current = append(current, additions...)
	proposed, err := BuildRing(current, WithVirtualNodesPerWeight(r.cfg.VirtualNodesPerWeight), WithLoadFactor(r.cfg.LoadFactor))
	if err != nil {
		return MigrationReport{}, err
	}
	return CompareRings(keys, r.RingSnapshot(), proposed), nil
}
