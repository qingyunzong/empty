package hotkey

import "sort"

// HotItem is one tracked key with its Space-Saving bounds.
//
// Count is the stored (upper-bound) estimated frequency. Error is the maximum
// over-estimation bound carried from the last eviction. The certified lower
// bound is Lower = Count - Error, so the true frequency satisfies
//
//	Lower <= trueFrequency(key) <= Count.
//
// A key is a guaranteed true heavy hitter at threshold T exactly when
// Count-Error > T (equivalently Lower > T). Keys with Count > T but
// Lower <= T are only candidates: the summary cannot certify that their
// true frequency crosses T.
type HotItem struct {
	Key   string
	Count uint64
	Error uint64
	Lower uint64
}

// SpaceSaving is a deterministic bounded Top-K tracker implementing the
// Space-Saving algorithm (Metwally, Agrawal, El Abbadi, 2005) on top of a
// Stream-Summary:
//
//   - items maps every monitored key to its item bucket for O(1) lookup;
//   - groups is a map from frequency to a doubly-linked frequency bucket;
//   - the frequency buckets themselves form a sorted doubly-linked list with
//     head at the minimum frequency, so eviction takes the head in O(1);
//   - item buckets are doubly linked inside their frequency group, and a
//     count change only relinks the affected buckets (O(1) pointer
//     migration). No full-table sorting happens on the update path; sorting
//     is used only when materializing a Top-K report over at most capacity
//     entries.
//
// The tracker keeps at most capacity monitored keys.
type SpaceSaving struct {
	capacity int
	items    map[string]*ssBucket
	groups   map[uint64]*freqGroup
	head     *freqGroup // minimum frequency group
	tail     *freqGroup // maximum frequency group
	size     int
	total    uint64
}

// ssBucket is one monitored item node. Its prev/next links chain it inside
// the item list of its frequency group.
type ssBucket struct {
	key   string
	count uint64
	err   uint64
	group *freqGroup
	prev  *ssBucket
	next  *ssBucket
}

// freqGroup is a frequency bucket: all item buckets in its item list share
// the same count freq. Frequency groups are linked in nondecreasing freq
// order via prev/next.
type freqGroup struct {
	freq uint64
	head *ssBucket
	tail *ssBucket
	prev *freqGroup
	next *freqGroup
}

// NewSpaceSaving creates a Stream-Summary tracking at most capacity keys.
func NewSpaceSaving(capacity int) *SpaceSaving {
	if capacity < 1 {
		panic("hotkey: Space-Saving capacity must be >= 1")
	}
	return &SpaceSaving{
		capacity: capacity,
		items:    make(map[string]*ssBucket, capacity),
		groups:   make(map[uint64]*freqGroup, capacity),
	}
}

// Capacity returns the maximum number of monitored keys K.
func (ss *SpaceSaving) Capacity() int { return ss.capacity }

// Size returns the number of currently monitored keys.
func (ss *SpaceSaving) Size() int { return ss.size }

// Total returns the total inserted weight.
func (ss *SpaceSaving) Total() uint64 { return ss.total }

// MemoryBytes returns the approximate fixed resident footprint. It does not
// grow with the stream length because at most capacity buckets are retained.
func (ss *SpaceSaving) MemoryBytes() int {
	return ss.capacity*128 + ss.capacity*64 + 64
}

// Reset drops all monitored state while retaining the capacity.
func (ss *SpaceSaving) Reset() {
	ss.items = make(map[string]*ssBucket, ss.capacity)
	ss.groups = make(map[uint64]*freqGroup, ss.capacity)
	ss.head = nil
	ss.tail = nil
	ss.size = 0
	ss.total = 0
}

// Update inserts one occurrence of key.
func (ss *SpaceSaving) Update(key string) {
	ss.UpdateN(key, 1)
}

// UpdateN inserts weight w for key using the Space-Saving Stream-Summary
// migration rules.
func (ss *SpaceSaving) UpdateN(key string, w uint64) {
	if w == 0 {
		return
	}
	ss.total += w

	if bucket, ok := ss.items[key]; ok {
		ss.migrate(bucket, bucket.count+w)
		return
	}

	if ss.size < ss.capacity {
		bucket := &ssBucket{key: key, count: w}
		ss.items[key] = bucket
		ss.size++
		ss.groupForFreq(w, nil).add(bucket)
		return
	}

	// Summary is full: evict a minimum-frequency bucket (the head group's
	// first item) and reuse its node for the incoming key. The new error
	// bound is the evicted minimum count, so the certified lower bound of
	// the replacement is exactly w.
	minGroup := ss.head
	minFreq := minGroup.freq
	victim := minGroup.head

	target := ss.groupForFreq(minFreq+w, minGroup)
	minGroup.remove(victim)
	if minGroup.head == nil {
		ss.unlinkGroup(minGroup)
		delete(ss.groups, minFreq)
	}
	delete(ss.items, victim.key)

	victim.key = key
	victim.count = minFreq + w
	victim.err = minFreq
	victim.prev = nil
	victim.next = nil
	victim.group = nil
	ss.items[key] = victim
	target.add(victim)
}

// migrate moves an existing bucket to the frequency group for newCount. The
// bucket's error bound is unchanged.
func (ss *SpaceSaving) migrate(bucket *ssBucket, newCount uint64) {
	oldGroup := bucket.group
	target := ss.groupForFreq(newCount, oldGroup)
	oldGroup.remove(bucket)
	if oldGroup.head == nil {
		ss.unlinkGroup(oldGroup)
		delete(ss.groups, oldGroup.freq)
	}
	bucket.count = newCount
	target.add(bucket)
}

// Lookup returns the bounded estimate for a monitored key. The boolean is
// false when the key is not currently monitored.
func (ss *SpaceSaving) Lookup(key string) (HotItem, bool) {
	bucket, ok := ss.items[key]
	if !ok {
		return HotItem{}, false
	}
	return bucket.toHotItem(), true
}

// Snapshot returns all monitored items sorted by Count descending, then Lower
// descending, then Key ascending for deterministic output.
func (ss *SpaceSaving) Snapshot() []HotItem {
	items := make([]HotItem, 0, ss.size)
	for _, bucket := range ss.items {
		items = append(items, bucket.toHotItem())
	}
	sortHotItems(items)
	return items
}

// TopK returns up to k monitored items ranked by estimated Count. If k <= 0
// or k >= Size, all monitored items are returned.
func (ss *SpaceSaving) TopK(k int) []HotItem {
	items := ss.Snapshot()
	if k > 0 && k < len(items) {
		items = items[:k]
	}
	return items
}

// GuaranteedHeavyHitters returns monitored keys whose certified lower bound is
// strictly above threshold: Count-Error > threshold. Every returned key is
// guaranteed by the Space-Saving bounds to have a true frequency above
// threshold.
func (ss *SpaceSaving) GuaranteedHeavyHitters(threshold uint64) []HotItem {
	var out []HotItem
	for _, item := range ss.Snapshot() {
		if item.Lower > threshold {
			out = append(out, item)
		}
	}
	return out
}

// CandidateHeavyHitters returns monitored keys with Count > threshold that are
// not certified (Count-Error <= threshold). Such keys may or may not truly
// cross the threshold and need a wider summary or exact backing store to
// confirm.
func (ss *SpaceSaving) CandidateHeavyHitters(threshold uint64) []HotItem {
	var out []HotItem
	for _, item := range ss.Snapshot() {
		if item.Count > threshold && item.Lower <= threshold {
			out = append(out, item)
		}
	}
	return out
}

func (b *ssBucket) toHotItem() HotItem {
	return HotItem{
		Key:   b.key,
		Count: b.count,
		Error: b.err,
		Lower: b.count - b.err,
	}
}

func sortHotItems(items []HotItem) {
	sort.Slice(items, func(i, j int) bool {
		if items[i].Count != items[j].Count {
			return items[i].Count > items[j].Count
		}
		if items[i].Lower != items[j].Lower {
			return items[i].Lower > items[j].Lower
		}
		return items[i].Key < items[j].Key
	})
}

// groupForFreq returns the frequency group for freq, creating and linking it
// in sorted order when absent. anchor is the group the migrating bucket
// currently belongs to (its frequency is strictly below freq on the update
// path); passing nil falls back to a head walk used during initial fill.
// The common unit-increment path performs zero or one list hop, i.e. O(1).
func (ss *SpaceSaving) groupForFreq(freq uint64, anchor *freqGroup) *freqGroup {
	if group, ok := ss.groups[freq]; ok {
		return group
	}
	group := &freqGroup{freq: freq}
	ss.groups[freq] = group

	pred := anchor
	if pred == nil || pred.freq >= freq {
		pred = nil
		for cur := ss.head; cur != nil && cur.freq < freq; cur = cur.next {
			pred = cur
		}
	} else {
		for pred.next != nil && pred.next.freq < freq {
			pred = pred.next
		}
	}

	if pred == nil {
		group.next = ss.head
		if ss.head != nil {
			ss.head.prev = group
		} else {
			ss.tail = group
		}
		ss.head = group
	} else {
		ss.linkGroupAfter(pred, group)
	}
	return group
}

func (g *freqGroup) add(bucket *ssBucket) {
	bucket.group = g
	bucket.prev = g.tail
	bucket.next = nil
	if g.tail != nil {
		g.tail.next = bucket
	} else {
		g.head = bucket
	}
	g.tail = bucket
}

func (g *freqGroup) remove(bucket *ssBucket) {
	if bucket.prev != nil {
		bucket.prev.next = bucket.next
	} else {
		g.head = bucket.next
	}
	if bucket.next != nil {
		bucket.next.prev = bucket.prev
	} else {
		g.tail = bucket.prev
	}
	bucket.prev = nil
	bucket.next = nil
	bucket.group = nil
}

func (ss *SpaceSaving) linkGroupAfter(prev, group *freqGroup) {
	group.prev = prev
	group.next = prev.next
	if prev.next != nil {
		prev.next.prev = group
	} else {
		ss.tail = group
	}
	prev.next = group
}

func (ss *SpaceSaving) unlinkGroup(group *freqGroup) {
	if group.prev != nil {
		group.prev.next = group.next
	} else {
		ss.head = group.next
	}
	if group.next != nil {
		group.next.prev = group.prev
	} else {
		ss.tail = group.prev
	}
	group.prev = nil
	group.next = nil
}
