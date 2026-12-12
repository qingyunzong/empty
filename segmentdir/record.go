package segmentdir

import (
	"encoding/binary"
	"time"
)

// Payload layout (all integers little-endian uvarint, all byte strings are
// uvarint-length prefixed):
//
//   register:   1 | gen | segment
//   commit:     2 | gen | addCount [segment...] | removeCount [id...]
//   checkpoint: 3 | gen | count [segment...]
//
// A frame header (length + CRC) wraps every payload; see journal.go.

type encoder struct {
	buf []byte
}

func (e *encoder) uvar(v uint64) {
	var tmp [binary.MaxVarintLen64]byte
	n := binary.PutUvarint(tmp[:], v)
	e.buf = append(e.buf, tmp[:n]...)
}

func (e *encoder) bytes(b []byte) {
	e.uvar(uint64(len(b)))
	e.buf = append(e.buf, b...)
}

func (e *encoder) str(s string) {
	e.uvar(uint64(len(s)))
	e.buf = append(e.buf, s...)
}

func (e *encoder) segment(s Segment) {
	e.uvar(s.ID)
	e.str(s.File)
	e.bytes(s.MinKey)
	e.bytes(s.MaxKey)
	e.uvar(uint64(s.Size))
	e.uvar(uint64(s.CreatedAt.UnixNano()))
}

type decoder struct {
	buf []byte
	err error
}

func (d *decoder) uvar() uint64 {
	if d.err != nil {
		return 0
	}
	v, n := binary.Uvarint(d.buf)
	if n <= 0 {
		d.err = errCorruptJournal
		return 0
	}
	d.buf = d.buf[n:]
	return v
}

func (d *decoder) bytes() []byte {
	n := d.uvar()
	if d.err != nil {
		return nil
	}
	if uint64(len(d.buf)) < n {
		d.err = errCorruptJournal
		return nil
	}
	out := make([]byte, n)
	copy(out, d.buf[:n])
	d.buf = d.buf[n:]
	return out
}

func (d *decoder) str() string {
	return string(d.bytes())
}

func (d *decoder) segment() Segment {
	var s Segment
	s.ID = d.uvar()
	s.File = d.str()
	s.MinKey = d.bytes()
	s.MaxKey = d.bytes()
	s.Size = int64(d.uvar())
	s.CreatedAt = time.Unix(0, int64(d.uvar()))
	return s
}

func encodeRegister(gen uint64, s Segment) []byte {
	e := encoder{buf: make([]byte, 0, 64)}
	e.uvar(recRegister)
	e.uvar(gen)
	e.segment(s)
	return e.buf
}

func encodeCommit(gen uint64, added []Segment, removed []uint64) []byte {
	e := encoder{buf: make([]byte, 0, 64+len(added)*48)}
	e.uvar(recCommit)
	e.uvar(gen)
	e.uvar(uint64(len(added)))
	for i := range added {
		e.segment(added[i])
	}
	e.uvar(uint64(len(removed)))
	for _, id := range removed {
		e.uvar(id)
	}
	return e.buf
}

func encodeCheckpoint(gen uint64, active []Segment) []byte {
	e := encoder{buf: make([]byte, 0, 32+len(active)*48)}
	e.uvar(recCheckpoint)
	e.uvar(gen)
	e.uvar(uint64(len(active)))
	for i := range active {
		e.segment(active[i])
	}
	return e.buf
}

// decodedRecord is one replayed state transition.
type decodedRecord struct {
	typ     uint64
	gen     uint64
	segment Segment
	added   []Segment
	removed []uint64
	active  []Segment
}

func decodeRecord(payload []byte) (decodedRecord, error) {
	d := decoder{buf: payload}
	rec := decodedRecord{typ: d.uvar()}
	switch rec.typ {
	case recRegister:
		rec.gen = d.uvar()
		rec.segment = d.segment()
	case recCommit:
		rec.gen = d.uvar()
		n := d.uvar()
		rec.added = make([]Segment, n)
		for i := range rec.added {
			rec.added[i] = d.segment()
		}
		m := d.uvar()
		rec.removed = make([]uint64, m)
		for i := range rec.removed {
			rec.removed[i] = d.uvar()
		}
	case recCheckpoint:
		rec.gen = d.uvar()
		n := d.uvar()
		rec.active = make([]Segment, n)
		for i := range rec.active {
			rec.active[i] = d.segment()
		}
	default:
		return rec, errCorruptJournal
	}
	if d.err != nil {
		return rec, d.err
	}
	if len(d.buf) != 0 {
		return rec, errCorruptJournal
	}
	return rec, nil
}
