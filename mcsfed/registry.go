package mcsfed

import (
	"sort"
	"sync"
	"time"
)

// DefaultHeartbeatTTL is the default liveness timeout for member heartbeats.
const DefaultHeartbeatTTL = 60 * time.Second

// Federation is the stateful, concurrency-safe aggregation registry intended
// to be held by the multi-cluster control-plane tuner. It keeps the latest
// legal ServiceExport per (Key, clusterID) and recomputes the full Result
// after every apply / withdrawal / expiry so re-election never leaves
// stale winner attributes behind.
type Federation struct {
	mu sync.RWMutex

	clock             func() time.Time
	heartbeatTTL      time.Duration
	defaultEndpointWt int

	exports map[Key]map[string]ServiceExport
	results map[Key]*Result
}

// FederationOption configures a Federation.
type FederationOption func(*Federation)

// WithClock injects the clock used to stamp reconciliation observations.
func WithClock(now func() time.Time) FederationOption {
	return func(f *Federation) {
		if now != nil {
			f.clock = now
		}
	}
}

// WithHeartbeatTTL sets the heartbeat staleness timeout used by ExpireStale.
func WithHeartbeatTTL(ttl time.Duration) FederationOption {
	return func(f *Federation) {
		if ttl > 0 {
			f.heartbeatTTL = ttl
		}
	}
}

// WithDefaultWeight sets the fallback integer endpoint weight used when an
// endpoint declares a non-positive Weight.
func WithDefaultWeight(weight int) FederationOption {
	return func(f *Federation) {
		if weight > 0 {
			f.defaultEndpointWt = weight
		}
	}
}

// NewFederation creates an empty Federation registry.
func NewFederation(opts ...FederationOption) *Federation {
	f := &Federation{
		clock:             time.Now,
		heartbeatTTL:      DefaultHeartbeatTTL,
		defaultEndpointWt: 1,
		exports:           make(map[Key]map[string]ServiceExport),
		results:           make(map[Key]*Result),
	}
	for _, opt := range opts {
		opt(f)
	}
	return f
}

// Apply upserts one member ServiceExport (including a fresh heartbeat) and
// immediately recomputes the aggregation result for its Key.
func (f *Federation) Apply(export ServiceExport) (*Result, error) {
	key := Key{Namespace: export.Namespace, Name: export.Name}
	normalized, err := normalizeExport(key, export)
	if err != nil {
		return nil, err
	}

	f.mu.Lock()
	defer f.mu.Unlock()

	if f.exports[key] == nil {
		f.exports[key] = make(map[string]ServiceExport)
	}
	f.exports[key][normalized.ClusterID] = normalized
	return f.recomputeLocked(key)
}

// Remove withdraws the ServiceExport declared by clusterID for key and
// re-elects immediately. removed reports whether a declaration existed. When
// the last declaration is removed the key is deleted and the returned result
// is nil.
func (f *Federation) Remove(key Key, clusterID string) (result *Result, removed bool, err error) {
	f.mu.Lock()
	defer f.mu.Unlock()

	clusters := f.exports[key]
	if clusters == nil {
		return f.results[key], false, nil
	}
	if _, ok := clusters[clusterID]; !ok {
		return f.results[key], false, nil
	}
	delete(clusters, clusterID)
	removed = true

	if len(clusters) == 0 {
		delete(f.exports, key)
		delete(f.results, key)
		return nil, true, nil
	}
	result, err = f.recomputeLocked(key)
	return result, true, err
}

// ExpiryReport describes one key whose stale heartbeats were purged.
type ExpiryReport struct {
	Key             Key
	RemovedClusters []string
	// Result is the recomputed aggregation after expiry; nil when no
	// declarations remain for the key.
	Result *Result
}

// ExpireStale removes every export whose LastHeartbeat is set and older than
// the configured TTL relative to now, then re-runs election for every
// affected key. Zero-heartbeat declarations are not considered stale.
func (f *Federation) ExpireStale(now time.Time) []ExpiryReport {
	f.mu.Lock()
	defer f.mu.Unlock()

	reports := make([]ExpiryReport, 0)
	for key, clusters := range f.exports {
		removed := make([]string, 0)
		for clusterID, export := range clusters {
			if export.LastHeartbeat.IsZero() {
				continue
			}
			if !now.Before(export.LastHeartbeat.Add(f.heartbeatTTL)) {
				delete(clusters, clusterID)
				removed = append(removed, clusterID)
			}
		}
		if len(removed) == 0 {
			continue
		}
		sort.Strings(removed)
		report := ExpiryReport{Key: key, RemovedClusters: removed}
		if len(clusters) == 0 {
			delete(f.exports, key)
			delete(f.results, key)
		} else {
			if result, err := f.recomputeLocked(key); err == nil {
				report.Result = result
			}
		}
		reports = append(reports, report)
	}

	sort.SliceStable(reports, func(i, j int) bool {
		return reports[i].Key.String() < reports[j].Key.String()
	})
	return reports
}

// Result returns the last recomputed result for key, or nil if unknown.
// The returned pointer must not be mutated by callers.
func (f *Federation) Result(key Key) *Result {
	f.mu.RLock()
	defer f.mu.RUnlock()
	return f.results[key]
}

// Keys returns all currently tracked aggregation keys in sorted order.
func (f *Federation) Keys() []Key {
	f.mu.RLock()
	defer f.mu.RUnlock()
	keys := make([]Key, 0, len(f.exports))
	for key := range f.exports {
		keys = append(keys, key)
	}
	sort.SliceStable(keys, func(i, j int) bool { return keys[i].String() < keys[j].String() })
	return keys
}

// Exports returns the stored declarations for key sorted by clusterID.
func (f *Federation) Exports(key Key) []ServiceExport {
	f.mu.RLock()
	defer f.mu.RUnlock()
	clusters := f.exports[key]
	out := make([]ServiceExport, 0, len(clusters))
	for _, export := range clusters {
		out = append(out, export)
	}
	sort.SliceStable(out, func(i, j int) bool { return out[i].ClusterID < out[j].ClusterID })
	return out
}

func (f *Federation) recomputeLocked(key Key) (*Result, error) {
	clusters := f.exports[key]
	exports := make([]ServiceExport, 0, len(clusters))
	for _, export := range clusters {
		exports = append(exports, export)
	}
	result, err := Aggregate(key, exports,
		WithObservedAt(f.clock().UTC()),
		WithDefaultEndpointWeight(f.defaultEndpointWt),
	)
	if err != nil {
		return nil, err
	}
	f.results[key] = result
	return result, nil
}
