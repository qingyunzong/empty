package tsrange

import (
	"sort"
	"unsafe"
)

// IndexEntry is a sparse checkpoint at the first record of a fixed-size group.
// Only timestamp and physical offset are retained; all entries are immutable
// after creation and are rebuilt by scanning the log during Open.
type IndexEntry struct {
	Timestamp int64
	Offset    int64
}

func indexEntrySize() int64 {
	return int64(unsafe.Sizeof(IndexEntry{}))
}

func indexBytes(entries []IndexEntry) int64 {
	return int64(len(entries)) * indexEntrySize()
}

func indexCapacityBytes(entries []IndexEntry) int64 {
	return int64(cap(entries)) * indexEntrySize()
}

// queryBounds returns the physical byte range that contains every group that
// may intersect [start, end]. The fast path is used only when every committed
// timestamp was non-decreasing.
func queryBounds(entries []IndexEntry, writeOffset int64, query QueryOptions) (int64, int64) {
	count := len(entries)

	firstAtOrAfterStart := sort.Search(count, func(index int) bool {
		return entries[index].Timestamp >= query.Start
	})

	begin := firstAtOrAfterStart
	switch {
	case begin == count:
		begin = count - 1
	case entries[begin].Timestamp > query.Start:
		begin--
	}
	if begin < 0 {
		begin = 0
	}

	var firstAfterEnd int
	if query.IncludeEnd {
		firstAfterEnd = sort.Search(count, func(index int) bool {
			return entries[index].Timestamp > query.End
		})
	} else {
		firstAfterEnd = sort.Search(count, func(index int) bool {
			return entries[index].Timestamp >= query.End
		})
	}

	startOffset := entries[begin].Offset
	endOffset := writeOffset
	if firstAfterEnd < count {
		endOffset = entries[firstAfterEnd].Offset
	}
	if endOffset < startOffset {
		endOffset = startOffset
	}
	return startOffset, endOffset
}

func timestampMatches(timestamp int64, query QueryOptions) bool {
	if query.IncludeStart {
		if timestamp < query.Start {
			return false
		}
	} else if timestamp <= query.Start {
		return false
	}

	if query.IncludeEnd {
		if timestamp > query.End {
			return false
		}
	} else if timestamp >= query.End {
		return false
	}
	return true
}
