package mvccwatermark

import (
	"errors"
	"sort"
	"sync"
	"sync/atomic"
)

// ErrEmptyKey is returned by write operations with an empty key.
var ErrEmptyKey = errors.New("mvccwatermark: empty key")

// Version is one MVCC value or delete marker in a modeled storage layer.
type Version struct {
	Key     string
	Seq     Seq
	Value   []byte
	Deleted bool
	Layer   int
}

// CommitObserver is called while the store write lock is held after a version
// has been installed. It is intended for test oracles and metrics.
type CommitObserver func(Version)

// GCReport describes one cleanup cycle.
type GCReport struct {
	Cycle              uint64
	Watermark          Seq
	RemovedVersions    int
	DroppedTombstones  int
	RetainedTombstones int
	RemainingVersions  int
	Landmark           Landmark
}

// LayeredStore is an in-memory multi-layer MVCC reference engine.
//
// Writes are installed in layer zero. Version.Layer records the logical layer
// containing a record; reads merge all layers and choose the newest version
// whose sequence is visible to the snapshot. GC uses Registry.Watermark and
// EvaluateTombstone before removing records.
//
// The data-structure mutex protects the modeled version map. The watermark
// registry itself remains lock-free and can be queried independently.
type LayeredStore struct {
	mu          sync.RWMutex
	registry    *Registry
	landmarks   *LandmarkStore
	bottomLayer int
	versions    map[string][]*Version
	cycle       atomic.Uint64
	highestSeq  atomic.Uint64

	// OnCommit, if non-nil, is invoked after every Put or Delete installation.
	OnCommit CommitObserver
}

// StoreOption configures a LayeredStore.
type StoreOption func(*LayeredStore)

// WithLandmark attaches durable cleanup landmark storage.
func WithLandmark(store *LandmarkStore) StoreOption {
	return func(s *LayeredStore) {
		s.landmarks = store
	}
}

// WithBottomLayer sets the index treated as the bottommost layer.
func WithBottomLayer(layer int) StoreOption {
	return func(s *LayeredStore) {
		if layer >= 0 {
			s.bottomLayer = layer
		}
	}
}

// NewLayeredStore creates a store using registry, or a new registry if nil.
func NewLayeredStore(registry *Registry, options ...StoreOption) *LayeredStore {
	if registry == nil {
		registry = NewRegistry()
	}
	store := &LayeredStore{
		registry:    registry,
		bottomLayer: 2,
		versions:    make(map[string][]*Version),
	}
	for _, option := range options {
		option(store)
	}
	return store
}

// Registry returns the watermark registry used by the store.
func (s *LayeredStore) Registry() *Registry {
	return s.registry
}

// BeginRead establishes a snapshot under the store read barrier. The returned
// lease owns the registry sequence and must be released after the read view closes.
func (s *LayeredStore) BeginRead() *Snapshot {
	s.mu.RLock()
	defer s.mu.RUnlock()
	return s.registry.Begin()
}

// Put installs a value version in the highest layer and returns its sequence.
func (s *LayeredStore) Put(key string, value []byte) (Seq, error) {
	if key == "" {
		return InvalidSeq, ErrEmptyKey
	}
	s.mu.Lock()
	defer s.mu.Unlock()

	seq := s.registry.CommitSeq()
	s.observeSeq(seq)
	version := &Version{
		Key:   key,
		Seq:   seq,
		Value: append([]byte(nil), value...),
		Layer: 0,
	}
	s.versions[key] = append(s.versions[key], version)
	if s.OnCommit != nil {
		s.OnCommit(cloneVersion(version))
	}
	return seq, nil
}

// Delete installs a tombstone in the highest layer and returns its sequence.
func (s *LayeredStore) Delete(key string) (Seq, error) {
	if key == "" {
		return InvalidSeq, ErrEmptyKey
	}
	s.mu.Lock()
	defer s.mu.Unlock()

	seq := s.registry.CommitSeq()
	s.observeSeq(seq)
	version := &Version{
		Key:     key,
		Seq:     seq,
		Deleted: true,
		Layer:   0,
	}
	s.versions[key] = append(s.versions[key], version)
	if s.OnCommit != nil {
		s.OnCommit(cloneVersion(version))
	}
	return seq, nil
}

// SeedVersion inserts a pre-existing layered record without allocating a
// registry sequence. It is intended for deterministic cross-layer tests.
func (s *LayeredStore) SeedVersion(version Version) {
	s.mu.Lock()
	defer s.mu.Unlock()
	copied := cloneVersion(&version)
	if copied.Layer < 0 {
		copied.Layer = 0
	}
	s.observeSeq(copied.Seq)
	s.versions[copied.Key] = append(s.versions[copied.Key], &copied)
}

func (s *LayeredStore) observeSeq(seq Seq) {
	for {
		current := s.highestSeq.Load()
		if uint64(seq) <= current {
			return
		}
		if s.highestSeq.CompareAndSwap(current, uint64(seq)) {
			return
		}
	}
}

// Get returns the value visible to snapshot. An absent key or a visible
// tombstone returns exists=false with nil error.
func (s *LayeredStore) Get(key string, snapshot *Snapshot) ([]byte, bool, error) {
	if snapshot == nil {
		return nil, false, errors.New("mvccwatermark: nil snapshot")
	}
	s.mu.RLock()
	defer s.mu.RUnlock()

	var visible *Version
	for _, version := range s.versions[key] {
		if version.Seq <= snapshot.Seq() && (visible == nil || version.Seq > visible.Seq) {
			visible = version
		}
	}
	if visible == nil || visible.Deleted {
		return nil, false, nil
	}
	return append([]byte(nil), visible.Value...), true, nil
}

// VersionCount returns the total number of modeled records.
func (s *LayeredStore) VersionCount() int {
	s.mu.RLock()
	defer s.mu.RUnlock()
	return s.versionCountLocked()
}

func (s *LayeredStore) versionCountLocked() int {
	count := 0
	for _, versions := range s.versions {
		count += len(versions)
	}
	return count
}

// Versions returns a clone of all records, sorted by key and sequence.
func (s *LayeredStore) Versions() []Version {
	s.mu.RLock()
	defer s.mu.RUnlock()

	result := make([]Version, 0, s.versionCountLocked())
	for _, versions := range s.versions {
		for _, version := range versions {
			result = append(result, cloneVersion(version))
		}
	}
	sort.Slice(result, func(i, j int) bool {
		if result[i].Key != result[j].Key {
			return result[i].Key < result[j].Key
		}
		return result[i].Seq < result[j].Seq
	})
	return result
}

// GCOnce runs one safe cleanup cycle using the live registry watermark.
func (s *LayeredStore) GCOnce() (GCReport, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.gcLocked(s.registry.Watermark())
}

// GCWithWatermark runs one cleanup cycle using an explicit conservative bound.
// It is used by crash-recovery coordinators that combine a persisted landmark
// with a freshly recovered registry.
func (s *LayeredStore) GCWithWatermark(watermark Seq) (GCReport, error) {
	if watermark == InvalidSeq {
		watermark = s.registry.Watermark()
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.gcLocked(watermark)
}

func (s *LayeredStore) gcLocked(watermark Seq) (GCReport, error) {
	cycle := s.cycle.Add(1)
	report := GCReport{Cycle: cycle, Watermark: watermark}

	for key, chain := range s.versions {
		sort.Slice(chain, func(i, j int) bool {
			return chain[i].Seq < chain[j].Seq
		})

		remove := make(map[*Version]bool)
		for index, version := range chain {
			if index+1 < len(chain) && watermark >= chain[index+1].Seq {
				remove[version] = true
				report.RemovedVersions++
			}
		}

		latest := chain[len(chain)-1]
		if latest.Deleted && !remove[latest] {
			olderValueRemains := false
			allOlderReclaimed := true
			for _, version := range chain[:len(chain)-1] {
				if remove[version] {
					continue
				}
				allOlderReclaimed = false
				if !version.Deleted {
					olderValueRemains = true
				}
			}

			decision := EvaluateTombstone(TombstoneInput{
				Key:                       key,
				TombstoneSeq:              latest.Seq,
				Layer:                     latest.Layer,
				Bottommost:                latest.Layer >= s.bottomLayer,
				OlderValueRemains:         olderValueRemains,
				AllOlderVersionsReclaimed: allOlderReclaimed,
				AllLayersCompacted:        true,
				Watermark:                 watermark,
			})

			if decision.Verdict.Retain() {
				report.RetainedTombstones++
			} else {
				remove[latest] = true
				report.RemovedVersions++
				report.DroppedTombstones++
			}
		}

		if len(remove) == 0 {
			continue
		}

		kept := make([]*Version, 0, len(chain)-len(remove))
		for _, version := range chain {
			if !remove[version] {
				kept = append(kept, version)
			}
		}
		if len(kept) == 0 {
			delete(s.versions, key)
		} else {
			s.versions[key] = kept
		}
	}

	report.RemainingVersions = s.versionCountLocked()
	if s.landmarks != nil {
		boundary := Seq(s.highestSeq.Load())
		if registryLast := s.registry.LastSeq(); registryLast > boundary {
			boundary = registryLast
		}
		landmark, err := s.landmarks.Advance(
			StageCommitted,
			boundary,
			watermark,
		)
		if err != nil {
			return report, err
		}
		report.Landmark = landmark
	}
	return report, nil
}

func cloneVersion(version *Version) Version {
	cloned := *version
	if version.Value != nil {
		cloned.Value = append([]byte(nil), version.Value...)
	}
	return cloned
}
