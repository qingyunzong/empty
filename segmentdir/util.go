package segmentdir

import (
	"encoding/binary"
	"hash/crc32"
	"os"
	"sort"
)

// fsyncDir flushes directory entry changes (create/rename/unlink) to disk,
// which is required for crash-safe rename-based file replacement on Linux.
func fsyncDir(dir string) error {
	f, err := os.Open(dir)
	if err != nil {
		return err
	}
	err = f.Sync()
	if cerr := f.Close(); err == nil {
		err = cerr
	}
	return err
}

func appendUvar(buf []byte, v uint64) []byte {
	var tmp [binary.MaxVarintLen64]byte
	n := binary.PutUvarint(tmp[:], v)
	return append(buf, tmp[:n]...)
}

func crc32Of(b []byte) uint64 {
	return uint64(crc32.ChecksumIEEE(b))
}

// buildFrame appends one length+CRC+payload frame to buf.
func buildFrame(buf []byte, payload []byte) []byte {
	buf = appendUvar(buf, uint64(len(payload)))
	buf = appendUvar(buf, crc32Of(payload))
	buf = append(buf, payload...)
	return buf
}

// Stats describes the current directory contents.
type Stats struct {
	ActiveSegments   int
	ObsoleteSegments int
	ActiveBytes      int64
	ObsoleteBytes    int64
	NextID           uint64
	Generation       uint64
}

// Stats returns a point-in-time snapshot of directory statistics.
func (d *Directory) Stats() Stats {
	d.mu.RLock()
	defer d.mu.RUnlock()
	var st Stats
	st.NextID = d.nextID
	st.Generation = d.gen
	st.ActiveSegments = len(d.active)
	for _, e := range d.entries {
		if e.state.Load() == uint32(stateActive) {
			st.ActiveBytes += e.seg.Size
		} else {
			st.ObsoleteSegments++
			st.ObsoleteBytes += e.seg.Size
		}
	}
	return st
}

// ActiveSegments returns a snapshot of all active segments ordered by MinKey.
// Unlike Snapshot it does not pin references; it is intended for lightweight
// reads that do not need a crash/concurrent-commit-stable lifecycle.
func (d *Directory) ActiveSegments() ([]Segment, error) {
	d.mu.RLock()
	defer d.mu.RUnlock()
	if d.closed {
		return nil, ErrClosed
	}
	out := make([]Segment, len(d.active))
	for i, id := range d.active {
		// Struct copy only: seg is immutable for the entry's lifetime, so the
		// shared key slices remain safe to read after the lock is released.
		out[i] = d.entries[id].seg
	}
	return out, nil
}

// Lookup returns the active segment whose range contains key, or false if no
// active segment covers it.
func (d *Directory) Lookup(key []byte) (Segment, bool) {
	d.mu.RLock()
	defer d.mu.RUnlock()
	if d.closed {
		return Segment{}, false
	}
	idx := sort.Search(len(d.active), func(i int) bool {
		return bytesLess(key, d.entries[d.active[i]].seg.MinKey)
	})
	// First segment with MinKey > key; the predecessor is the only candidate.
	if idx == 0 {
		return Segment{}, false
	}
	e := d.entries[d.active[idx-1]]
	if bytesLess(key, e.seg.MinKey) || bytesLess(e.seg.MaxKey, key) {
		return Segment{}, false
	}
	return e.seg, true
}

func bytesLess(a, b []byte) bool {
	// Inline byte-slice lexicographic comparison to keep the lookup hot path
	// free of an extra call frame.
	i := 0
	for ; i < len(a) && i < len(b); i++ {
		if a[i] != b[i] {
			return a[i] < b[i]
		}
	}
	return len(a) < len(b)
}
