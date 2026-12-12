package intervalstats

import "sort"

// versionedValue is one entry in a key's history: the cumulative value of
// the key as of version.
type versionedValue struct {
	version uint64
	value   int64
}

// keyEntry holds the full MVCC history of one key, ascending by version.
type keyEntry struct {
	key  string
	hist []versionedValue
}

// valueAt returns the cumulative value of the key as of version, or 0 if
// the key did not exist yet at that version.
func (e *keyEntry) valueAt(version uint64) int64 {
	i := sort.Search(len(e.hist), func(i int) bool { return e.hist[i].version > version }) - 1
	if i < 0 {
		return 0
	}
	return e.hist[i].value
}

// prune discards history strictly older than minVersion while keeping the
// latest entry at or below minVersion as a floor, so queries at versions
// >= minVersion remain exact.
func (e *keyEntry) prune(minVersion uint64) {
	h := e.hist
	i := sort.Search(len(h), func(i int) bool { return h[i].version >= minVersion })
	if i == 0 {
		return
	}
	out := make([]versionedValue, 0, len(h)-i+1)
	out = append(out, h[i-1])
	out = append(out, h[i:]...)
	e.hist = out
}

// bucketSplit is the size at which a bucket is split in two.
const bucketSplit = 128

// orderedIndex is an ordered map from key to *keyEntry implemented as a
// slice of sorted buckets. Point inserts cost O(log n + bucketSplit)
// instead of the O(n) memmove of a flat sorted slice, and range scans are
// linear in the number of matching keys.
type orderedIndex struct {
	buckets [][]*keyEntry // buckets are non-empty, non-overlapping, sorted
	n       int           // total number of keys
}

// locate returns the bucket and position where key lives or would be
// inserted.
func (ix *orderedIndex) locate(key string) (bi, pos int, found bool) {
	bi = sort.Search(len(ix.buckets), func(i int) bool {
		b := ix.buckets[i]
		return b[len(b)-1].key >= key
	})
	if bi == len(ix.buckets) {
		return bi, 0, false
	}
	b := ix.buckets[bi]
	pos = sort.Search(len(b), func(i int) bool { return b[i].key >= key })
	if pos < len(b) && b[pos].key == key {
		return bi, pos, true
	}
	return bi, pos, false
}

func (ix *orderedIndex) get(key string) *keyEntry {
	bi, pos, found := ix.locate(key)
	if !found {
		return nil
	}
	return ix.buckets[bi][pos]
}

func (ix *orderedIndex) getOrInsert(key string) *keyEntry {
	bi, pos, found := ix.locate(key)
	if found {
		return ix.buckets[bi][pos]
	}
	e := &keyEntry{key: key}
	ix.n++
	if bi == len(ix.buckets) {
		ix.buckets = append(ix.buckets, []*keyEntry{e})
		return e
	}
	b := ix.buckets[bi]
	b = append(b, nil)
	copy(b[pos+1:], b[pos:])
	b[pos] = e
	ix.buckets[bi] = b
	if len(b) >= bucketSplit {
		mid := len(b) / 2
		nb := make([]*keyEntry, len(b)-mid)
		copy(nb, b[mid:])
		ix.buckets[bi] = b[:mid:mid]
		ix.buckets = append(ix.buckets, nil)
		copy(ix.buckets[bi+2:], ix.buckets[bi+1:])
		ix.buckets[bi+1] = nb
	}
	return e
}

// rangeSum returns the sum of the cumulative values, as of version, of all
// keys in [lo, hi). If hasHi is false the interval is unbounded above.
func (ix *orderedIndex) rangeSum(version uint64, lo, hi string, hasHi bool) int64 {
	bi, pos, _ := ix.locate(lo)
	var sum int64
	for ; bi < len(ix.buckets); bi++ {
		b := ix.buckets[bi]
		for ; pos < len(b); pos++ {
			e := b[pos]
			if hasHi && e.key >= hi {
				return sum
			}
			sum += e.valueAt(version)
		}
		pos = 0
	}
	return sum
}

func (ix *orderedIndex) pruneAll(minVersion uint64) {
	for _, b := range ix.buckets {
		for _, e := range b {
			e.prune(minVersion)
		}
	}
}
