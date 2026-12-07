package wtinylfu

const (
	sketchRows   = 4
	maxCounter   = 15
	countersPerW = 16 // 4-bit counters packed into uint64
)

// frequencySketch is the W-TinyLFU admission estimator.
//
// It combines:
//   - a 4-row Count-Min Sketch of 4-bit saturating counters (cap 15), and
//   - a Doorkeeper Bloom filter that records first-time encounters.
//
// A key's first access only sets the Doorkeeper; later accesses increment the
// four sketch rows. The estimate is the minimum row count plus one when the
// Doorkeeper still holds the key. Once sampleSize accesses have been observed
// every counter is halved and the Doorkeeper is cleared (aging).
type frequencySketch struct {
	width      int
	rowWords   int
	rows       [sketchRows][]uint64
	doorkeeper []uint64
	sampleSize int64
	size       int64
}

func newFrequencySketch(maxWeight int64, sampleSize int64) *frequencySketch {
	w := int(64)
	for w < int(maxWeight) {
		w <<= 1
	}
	words := w / countersPerW
	s := &frequencySketch{
		width:      w,
		rowWords:   words,
		doorkeeper: make([]uint64, words),
		sampleSize: sampleSize,
	}
	for r := 0; r < sketchRows; r++ {
		s.rows[r] = make([]uint64, words)
	}
	return s
}

// rowIndex derives one independent counter index per sketch row.
func (s *frequencySketch) rowIndex(h uint64, row int) int {
	mix := splitmix64(h + uint64(row+1)*0x9e3779b97f4a7c15)
	return int(mix) & (s.width - 1)
}

func counterAt(words []uint64, idx int) uint64 {
	pos := idx >> 4
	shift := uint(idx&(countersPerW-1)) * 4
	return (words[pos] >> shift) & maxCounter
}

func incrementCounter(words []uint64, idx int) {
	pos := idx >> 4
	shift := uint(idx&(countersPerW-1)) * 4
	cur := (words[pos] >> shift) & maxCounter
	if cur < maxCounter {
		words[pos] += 1 << shift
	}
}

func (s *frequencySketch) doorBit(h uint64, row int) (int, uint64) {
	idx := s.rowIndex(h, row)
	pos := idx >> 6
	mask := uint64(1) << uint(idx&63)
	return pos, mask
}

func (s *frequencySketch) doorSet(h uint64) {
	for r := 0; r < sketchRows; r++ {
		pos, mask := s.doorBit(h, r)
		s.doorkeeper[pos] |= mask
	}
}

func (s *frequencySketch) doorHas(h uint64) bool {
	for r := 0; r < sketchRows; r++ {
		pos, mask := s.doorBit(h, r)
		if s.doorkeeper[pos]&mask == 0 {
			return false
		}
	}
	return true
}

func (s *frequencySketch) doorClear() {
	for i := range s.doorkeeper {
		s.doorkeeper[i] = 0
	}
}

// add records one access of the key identified by hash.
func (s *frequencySketch) add(h uint64) {
	s.size++
	if !s.doorHas(h) {
		// First encounter: only register in the Doorkeeper.
		s.doorSet(h)
	} else {
		// Repeat encounter: saturate-increment all four sketch rows.
		for r := 0; r < sketchRows; r++ {
			incrementCounter(s.rows[r], s.rowIndex(h, r))
		}
	}
	if s.size >= s.sampleSize {
		s.reset()
	}
}

// estimate returns the frequency estimate for the key identified by hash.
func (s *frequencySketch) estimate(h uint64) int {
	minCount := uint64(maxCounter)
	for r := 0; r < sketchRows; r++ {
		c := counterAt(s.rows[r], s.rowIndex(h, r))
		if c < minCount {
			minCount = c
		}
	}
	if s.doorHas(h) {
		minCount++
	}
	return int(minCount)
}

// reset halves every 4-bit counter, clears the Doorkeeper and starts a new
// sampling window.
func (s *frequencySketch) reset() {
	for r := 0; r < sketchRows; r++ {
		for i, word := range s.rows[r] {
			// Halve each 4-bit nibble independently; the 0x77.. mask
			// discards the bit shifted across a nibble boundary.
			s.rows[r][i] = (word >> 1) & 0x7777777777777777
		}
	}
	s.doorClear()
	s.size = 0
}

// ensureWidth grows the estimator after a capacity increase; counters start
// fresh because the old layout cannot be remapped meaningfully.
func (s *frequencySketch) ensureWidth(maxWeight int64, sampleSize int64) bool {
	w := int(64)
	for w < int(maxWeight) {
		w <<= 1
	}
	if w == s.width && sampleSize == s.sampleSize {
		return false
	}
	grown := *newFrequencySketch(maxWeight, sampleSize)
	*s = grown
	return true
}
