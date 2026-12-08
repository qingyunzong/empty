package detsched

// keyMap is a pointer-free open-addressing hash table mapping byte-slice keys
// to dense integer ids. Storing ids instead of *keyState keeps the whole table
// free of heap pointers, so the garbage collector never scans it, and the hash
// uses the same cheap integer mixer as the store shards.
//
// Slot 0 is reserved as the empty marker; real ids are 1-based.
type keyMap struct {
	slots []keySlot
	mask  uint64
	used  int
	keys  [][]byte
}

type keySlot struct {
	hash uint64
	id   int
}

func newKeyMap(capHint int) *keyMap {
	size := 8
	for size < capHint*2 {
		size <<= 1
	}
	return &keyMap{
		slots: make([]keySlot, size),
		mask:  uint64(size - 1),
		keys:  make([][]byte, 0, capHint),
	}
}

// lookupOrInsert returns the id for key, allocating id=next on first sight.
// The boolean reports whether a new id was created.
func (m *keyMap) lookupOrInsert(key []byte) (int, bool) {
	if m.used*2 >= len(m.slots) {
		m.grow()
	}
	h := keyHash(key)
	idx := h & m.mask
	for {
		s := &m.slots[idx]
		if s.id == 0 {
			m.used++
			m.keys = append(m.keys, append([]byte(nil), key...))
			s.hash = h
			s.id = m.used
			return s.id, true
		}
		if s.hash == h {
			// Hash collision: compare against the canonical key bytes.
			if bytesEqual(m.keys[s.id-1], key) {
				return s.id, false
			}
		}
		idx = (idx + 1) & m.mask
	}
}

func (m *keyMap) grow() {
	old := m.slots
	size := len(old) * 2
	m.slots = make([]keySlot, size)
	m.mask = uint64(size - 1)
	for _, s := range old {
		if s.id == 0 {
			continue
		}
		idx := s.hash & m.mask
		for m.slots[idx].id != 0 {
			idx = (idx + 1) & m.mask
		}
		m.slots[idx] = s
	}
}

func bytesEqual(a, b []byte) bool {
	if len(a) != len(b) {
		return false
	}
	for i := range a {
		if a[i] != b[i] {
			return false
		}
	}
	return true
}
