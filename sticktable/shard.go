package sticktable

import "time"

// NodeID identifies a peer node. Shards are partitioned by NodeID so that
// counters and rates from distinct sources never overwrite one another.
type NodeID string

// Shard holds the metric columns contributed by one source node for one key.
// It is the unit of replication between peers.
type Shard struct {
	// K is the stick-table key this shard belongs to.
	K Key

	Source NodeID

	// Monotonic logical version within the source's stream. Remote shards are
	// applied only when Version is strictly newer, making delivery idempotent.
	Version uint64

	// General-purpose counter (gpc0), additive across sources.
	GPC0 int64

	// Current connection count (conn_cur), a per-source gauge with its own
	// observation timestamp used for last-writer resolution within a source.
	ConnCur    int64
	ConnTickMs int64

	// Backend server binding. This is an overwrite-style property resolved by
	// last-writer-wins; NodeID breaks timestamp ties deterministically.
	ServerID   string
	ServerTick int64

	// Sliding request frequency counters, one per configured period.
	Rates map[time.Duration]FreqCtr

	// Expiry deadline (absolute, unix milliseconds). Zero means no TTL.
	ExpireTickMs int64
}

// clone returns a deep copy of the shard.
func (s Shard) clone() Shard {
	out := s
	if s.Rates != nil {
		out.Rates = make(map[time.Duration]FreqCtr, len(s.Rates))
		for period, ctr := range s.Rates {
			out.Rates[period] = ctr
		}
	}
	return out
}

// rate returns the counter for period, or the zero value if absent.
func (s Shard) rate(period time.Duration) FreqCtr {
	if ctr, ok := s.Rates[period]; ok {
		return ctr
	}
	return FreqCtr{Period: period}
}
