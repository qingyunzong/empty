package delayidx

const (
	wheelBits   = 8
	wheelSize   = 1 << wheelBits
	wheelMask   = wheelSize - 1
	wheelLevels = 5
)

// wheelSpan is the number of ticks covered by the wheel: 2^(8*5).
const wheelSpan = int64(1) << (wheelBits * wheelLevels)

const (
	entryPending uint8 = iota
	entryDelivered
)

type entry struct {
	id       string
	due      int64 // absolute tick used by the wheel
	dueNanos int64 // exact deadline
	rev      uint64
	payload  []byte
	state    uint8

	prev *entry
	next *entry

	level int8
	slot  int16
}

type slot struct {
	head *entry
	tail *entry
}

type wheel struct {
	cur    int64
	slots  [wheelLevels][wheelSize]slot
	length int
}

func newWheel(nowTick int64) *wheel {
	return &wheel{cur: nowTick}
}

func (w *wheel) insert(e *entry) {
	if e.due <= w.cur {
		e.level = 0
		e.slot = int16(w.cur & wheelMask)
	} else {
		delta := e.due - w.cur
		level := 0
		for level+1 < wheelLevels {
			if delta < (int64(1) << (wheelBits * (level + 1))) {
				break
			}
			level++
		}
		e.level = int8(level)
		e.slot = int16((e.due >> (wheelBits * level)) & wheelMask)
	}
	w.link(e)
}

func (w *wheel) link(e *entry) {
	s := &w.slots[e.level][e.slot]
	e.prev = s.tail
	e.next = nil
	if s.tail != nil {
		s.tail.next = e
	} else {
		s.head = e
	}
	s.tail = e
	w.length++
}

func (w *wheel) remove(e *entry) {
	if e.level < 0 {
		return
	}
	s := &w.slots[e.level][e.slot]
	if e.prev != nil {
		e.prev.next = e.next
	} else {
		s.head = e.next
	}
	if e.next != nil {
		e.next.prev = e.prev
	} else {
		s.tail = e.prev
	}
	e.prev = nil
	e.next = nil
	e.level = -1
	e.slot = -1
	w.length--
}

func (w *wheel) take(level int, idx int) *entry {
	s := &w.slots[level][idx]
	head := s.head
	s.head = nil
	s.tail = nil
	if head != nil {
		// Count the chain so length remains O(1)-accurate even for
		// rebuilds that detach many entries at once.
		for e := head; e != nil; e = e.next {
			e.level = -1
			e.slot = -1
			w.length--
		}
		head.prev = nil
	}
	return head
}

// advance moves the wheel to target and returns every entry whose deadline is
// at or before target. The returned chain is in unbounded list form.
func (w *wheel) advance(target int64, rebuildThreshold int64, out *[]*entry) {
	if target < w.cur {
		target = w.cur
	}
	// Entries inserted with a deadline at or before the current tick live in
	// the current level-0 slot. Drain it before moving past that slot.
	w.collectSlot(0, int(w.cur&wheelMask), out)
	if target-w.cur > rebuildThreshold {
		w.rebuild(target, out)
	} else {
		for w.cur < target {
			next := w.cur + 1
			w.cur = next
			w.cascade(next)
			w.collectSlot(0, int(next&wheelMask), out)
		}
	}
}

func (w *wheel) cascade(now int64) {
	for level := wheelLevels - 1; level >= 1; level-- {
		span := int64(1) << (wheelBits * level)
		if now%span != 0 {
			continue
		}
		idx := int((now >> (wheelBits * level)) & wheelMask)
		head := w.take(level, idx)
		for e := head; e != nil; {
			next := e.next
			e.prev = nil
			e.next = nil
			w.insert(e)
			e = next
		}
	}
}

func (w *wheel) collectSlot(level int, idx int, out *[]*entry) {
	head := w.take(level, idx)
	for e := head; e != nil; {
		next := e.next
		e.prev = nil
		e.next = nil
		*out = append(*out, e)
		e = next
	}
}

// rebuild is used for very large clock jumps. It is proportional to the
// number of scheduled entries rather than to the number of elapsed ticks.
func (w *wheel) rebuild(target int64, out *[]*entry) {
	var live []*entry
	for level := 0; level < wheelLevels; level++ {
		for idx := 0; idx < wheelSize; idx++ {
			head := w.take(level, idx)
			for e := head; e != nil; {
				next := e.next
				e.prev = nil
				e.next = nil
				if e.due <= target {
					*out = append(*out, e)
				} else {
					live = append(live, e)
				}
				e = next
			}
		}
	}
	w.cur = target
	for _, e := range live {
		w.insert(e)
	}
}
