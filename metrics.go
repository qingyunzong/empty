package boundedhash

import (
	"sort"
	"sync"
	"sync/atomic"
)

// KeyStat is a point-in-time hotspot metric for one routing key.
type KeyStat struct {
	Key          string
	ActiveLoad   int64
	RequestCount uint64
}

type keyCounter struct {
	active       atomic.Int64
	requestCount atomic.Uint64
}

type keyMetricRegistry struct {
	enabled  bool
	counters sync.Map // map[string]*keyCounter
}

func newKeyMetricRegistry(enabled bool) *keyMetricRegistry {
	return &keyMetricRegistry{enabled: enabled}
}

func (r *keyMetricRegistry) acquire(key string) *keyCounter {
	if r == nil || !r.enabled {
		return nil
	}
	value, _ := r.counters.LoadOrStore(key, &keyCounter{})
	counter := value.(*keyCounter)
	counter.active.Add(1)
	counter.requestCount.Add(1)
	return counter
}

func (c *keyCounter) release() {
	if c != nil {
		c.active.Add(-1)
	}
}

// HotKeys returns keys whose current active load is at least minActive. The
// result is sorted by active load descending and then request count descending.
// If limit is positive, at most limit keys are returned.
func (r *Router) HotKeys(minActive int64, limit int) []KeyStat {
	if r == nil || r.keyMetrics == nil || !r.cfg.TrackKeyMetrics {
		return nil
	}
	stats := make([]KeyStat, 0)
	r.keyMetrics.counters.Range(func(key any, value any) bool {
		counter := value.(*keyCounter)
		active := counter.active.Load()
		if active >= minActive {
			stats = append(stats, KeyStat{
				Key:          key.(string),
				ActiveLoad:   active,
				RequestCount: counter.requestCount.Load(),
			})
		}
		return true
	})
	sort.Slice(stats, func(i, j int) bool {
		if stats[i].ActiveLoad != stats[j].ActiveLoad {
			return stats[i].ActiveLoad > stats[j].ActiveLoad
		}
		return stats[i].RequestCount > stats[j].RequestCount
	})
	if limit > 0 && len(stats) > limit {
		stats = stats[:limit]
	}
	return stats
}

// TopKeys returns the most frequently routed keys by cumulative request count.
func (r *Router) TopKeys(limit int) []KeyStat {
	if r == nil || r.keyMetrics == nil || !r.cfg.TrackKeyMetrics {
		return nil
	}
	stats := make([]KeyStat, 0)
	r.keyMetrics.counters.Range(func(key any, value any) bool {
		counter := value.(*keyCounter)
		stats = append(stats, KeyStat{
			Key:          key.(string),
			ActiveLoad:   counter.active.Load(),
			RequestCount: counter.requestCount.Load(),
		})
		return true
	})
	sort.Slice(stats, func(i, j int) bool {
		if stats[i].RequestCount != stats[j].RequestCount {
			return stats[i].RequestCount > stats[j].RequestCount
		}
		return stats[i].ActiveLoad > stats[j].ActiveLoad
	})
	if limit > 0 && len(stats) > limit {
		stats = stats[:limit]
	}
	return stats
}
