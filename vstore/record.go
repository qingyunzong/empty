package vstore

import (
	"encoding/binary"
	"errors"
	"hash/fnv"
)

// WAL record op kinds. Advance and merge records carry deltas only; replay
// folds them with component-wise max, which is idempotent and order
// independent, so recovery always converges to the same causal state.
const (
	opAdvance  byte = 1 // entity counter advanced; carries node + new value
	opMerge    byte = 2 // remote snapshot merged; carries the snapshot
	opConflict byte = 3 // concurrent merge detected; carries both clocks
	opResolve  byte = 4 // conflict resolved; carries the resolution clock
)

var errCorruptRecord = errors.New("vstore: corrupt WAL record")

func appendUint16(b []byte, v uint16) []byte {
	var tmp [2]byte
	binary.LittleEndian.PutUint16(tmp[:], v)
	return append(b, tmp[:]...)
}

func appendUint64(b []byte, v uint64) []byte {
	var tmp [8]byte
	binary.LittleEndian.PutUint64(tmp[:], v)
	return append(b, tmp[:]...)
}

func appendString(b []byte, s string) []byte {
	b = appendUint16(b, uint16(len(s)))
	return append(b, s...)
}

// appendClock encodes the clock canonically (keys sorted) so identical
// clocks always produce identical bytes.
func appendClock(b []byte, c Clock) []byte {
	b = appendUint16(b, uint16(len(c.pairs)))
	for _, p := range c.pairs {
		b = appendString(b, p.node)
		b = appendUint64(b, p.val)
	}
	return b
}

func encodeAdvanceRec(b []byte, seq uint64, entity, node string, val uint64) []byte {
	b = append(b, opAdvance)
	b = appendUint64(b, seq)
	b = appendString(b, entity)
	b = appendString(b, node)
	return appendUint64(b, val)
}

func encodeMergeRec(b []byte, seq uint64, entity string, remote Clock) []byte {
	b = append(b, opMerge)
	b = appendUint64(b, seq)
	b = appendString(b, entity)
	return appendClock(b, remote)
}

func encodeConflictRec(b []byte, seq uint64, c Conflict) []byte {
	b = append(b, opConflict)
	b = appendUint64(b, seq)
	b = appendString(b, c.Entity)
	b = appendUint64(b, c.ID)
	b = appendClock(b, c.Local)
	return appendClock(b, c.Remote)
}

func encodeResolveRec(b []byte, seq uint64, entity string, id uint64, c Clock) []byte {
	b = append(b, opResolve)
	b = appendUint64(b, seq)
	b = appendString(b, entity)
	b = appendUint64(b, id)
	return appendClock(b, c)
}

// conflictID derives a deterministic ID from the entity and the concurrent
// remote snapshot, so repeated detections of the same divergence dedupe to
// a single persistent mark.
func conflictID(entity string, remote Clock) uint64 {
	var buf []byte
	buf = appendString(buf, entity)
	buf = appendClock(buf, remote)
	h := fnv.New64a()
	h.Write(buf)
	return h.Sum64()
}

// decoder is a cursor over a record payload.
type decoder struct {
	b   []byte
	err error
}

func (d *decoder) uint8() byte {
	if d.err != nil {
		return 0
	}
	if len(d.b) < 1 {
		d.err = errCorruptRecord
		return 0
	}
	v := d.b[0]
	d.b = d.b[1:]
	return v
}

func (d *decoder) uint16() uint16 {
	if d.err != nil {
		return 0
	}
	if len(d.b) < 2 {
		d.err = errCorruptRecord
		return 0
	}
	v := binary.LittleEndian.Uint16(d.b)
	d.b = d.b[2:]
	return v
}

func (d *decoder) uint64() uint64 {
	if d.err != nil {
		return 0
	}
	if len(d.b) < 8 {
		d.err = errCorruptRecord
		return 0
	}
	v := binary.LittleEndian.Uint64(d.b)
	d.b = d.b[8:]
	return v
}

func (d *decoder) str() string {
	n := int(d.uint16())
	if d.err != nil {
		return ""
	}
	if len(d.b) < n {
		d.err = errCorruptRecord
		return ""
	}
	s := string(d.b[:n])
	d.b = d.b[n:]
	return s
}

func (d *decoder) clock() Clock {
	n := int(d.uint16())
	c := NewClock()
	for i := 0; i < n; i++ {
		node := d.str()
		val := d.uint64()
		if d.err != nil {
			return Clock{}
		}
		if val != 0 {
			c.pairs = append(c.pairs, clockPair{node, val})
		}
	}
	return c
}
