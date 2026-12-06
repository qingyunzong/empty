package diskbuffer

import "sort"

// IDRange is an inclusive, sorted-by-start interval of global record IDs.
type IDRange struct {
	Start uint64 `json:"start"`
	End   uint64 `json:"end"`
}

type ackTracker struct {
	// watermark is the largest contiguous globally acknowledged record ID.
	watermark uint64
	// acked contains disjoint, merged acknowledged intervals above watermark.
	acked []IDRange
	// claimed contains disjoint intervals handed to readers but not yet acked.
	claimed []IDRange
}

func newAckTracker(watermark uint64, persistedRanges []IDRange) *ackTracker {
	tracker := &ackTracker{watermark: watermark}
	for _, r := range persistedRanges {
		if r.Start <= r.End && r.End > tracker.watermark {
			tracker.acked = append(tracker.acked, r)
		}
	}
	tracker.acked = mergeIDRanges(tracker.acked)
	tracker.advanceWatermark()
	return tracker
}

func (t *ackTracker) ackIDs(ids []uint64) uint64 {
	if len(ids) == 0 {
		return t.watermark
	}
	t.acked = addIDRanges(mergeIDRanges(t.acked), idsToRanges(ids))
	t.claimed = subtractIDs(t.claimed, ids)
	t.advanceWatermark()
	return t.watermark
}

func (t *ackTracker) addClaimedIDs(ids []uint64) {
	if len(ids) == 0 {
		return
	}
	t.claimed = mergeIDRanges(append(t.claimed, idsToRanges(ids)...))
}

func (t *ackTracker) isAcked(id uint64) bool {
	return id <= t.watermark || containsIDRange(t.acked, id)
}

func (t *ackTracker) coversRange(start, end uint64) bool {
	if start > end {
		return false
	}
	if end <= t.watermark {
		return true
	}
	position := start
	if position <= t.watermark {
		position = t.watermark + 1
	}
	for _, r := range t.acked {
		if r.End < position {
			continue
		}
		if r.Start > position {
			return false
		}
		if r.End >= end {
			return true
		}
		position = r.End + 1
	}
	return position > end
}

func (t *ackTracker) advanceWatermark() {
	for {
		next := t.watermark + 1
		if next == 0 || !containsIDRange(t.acked, next) {
			break
		}
		t.watermark = next
	}
	filtered := make([]IDRange, 0, len(t.acked))
	for _, r := range t.acked {
		if r.End > t.watermark {
			filtered = append(filtered, r)
		}
	}
	t.acked = filtered
}

func (t *ackTracker) claimedCount() uint64 {
	var total uint64
	for _, r := range t.claimed {
		total += r.End - r.Start + 1
	}
	return total
}

func (t *ackTracker) claimedRanges() []IDRange {
	return cloneIDRanges(t.claimed)
}

func (t *ackTracker) ackedRanges() []IDRange {
	return cloneIDRanges(t.acked)
}

func idsToRanges(ids []uint64) []IDRange {
	if len(ids) == 0 {
		return nil
	}
	sortedIDs := append([]uint64(nil), ids...)
	sort.Slice(sortedIDs, func(i, j int) bool { return sortedIDs[i] < sortedIDs[j] })

	ranges := make([]IDRange, 0, len(sortedIDs))
	start := sortedIDs[0]
	end := start
	for _, id := range sortedIDs[1:] {
		if id == end {
			continue
		}
		if id == end+1 {
			end = id
			continue
		}
		ranges = append(ranges, IDRange{Start: start, End: end})
		start = id
		end = id
	}
	ranges = append(ranges, IDRange{Start: start, End: end})
	return mergeIDRanges(ranges)
}

func addIDRanges(existing []IDRange, additions []IDRange) []IDRange {
	combined := make([]IDRange, 0, len(existing)+len(additions))
	combined = append(combined, existing...)
	combined = append(combined, additions...)
	return mergeIDRanges(combined)
}

func mergeIDRanges(ranges []IDRange) []IDRange {
	if len(ranges) == 0 {
		return nil
	}
	sorted := append([]IDRange(nil), ranges...)
	sort.Slice(sorted, func(i, j int) bool {
		if sorted[i].Start != sorted[j].Start {
			return sorted[i].Start < sorted[j].Start
		}
		return sorted[i].End < sorted[j].End
	})

	merged := make([]IDRange, 0, len(sorted))
	current := sorted[0]
	for _, next := range sorted[1:] {
		if next.Start <= current.End+1 {
			if next.End > current.End {
				current.End = next.End
			}
			continue
		}
		merged = append(merged, current)
		current = next
	}
	merged = append(merged, current)
	return merged
}

func containsIDRange(ranges []IDRange, id uint64) bool {
	index := sort.Search(len(ranges), func(i int) bool {
		return ranges[i].End >= id
	})
	return index < len(ranges) && ranges[index].Start <= id
}

func subtractIDs(ranges []IDRange, ids []uint64) []IDRange {
	if len(ranges) == 0 || len(ids) == 0 {
		return cloneIDRanges(ranges)
	}
	sortedIDs := append([]uint64(nil), ids...)
	sort.Slice(sortedIDs, func(i, j int) bool { return sortedIDs[i] < sortedIDs[j] })

	result := make([]IDRange, 0, len(ranges)+len(sortedIDs))
	for _, r := range ranges {
		cursor := r.Start
		for _, id := range sortedIDs {
			if id < cursor {
				continue
			}
			if id > r.End {
				break
			}
			if id == cursor {
				cursor++
			} else {
				result = append(result, IDRange{Start: cursor, End: id - 1})
				cursor = id + 1
			}
		}
		if cursor <= r.End {
			result = append(result, IDRange{Start: cursor, End: r.End})
		}
	}
	return mergeIDRanges(result)
}

func cloneIDRanges(ranges []IDRange) []IDRange {
	if len(ranges) == 0 {
		return nil
	}
	return append([]IDRange(nil), ranges...)
}
