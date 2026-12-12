package taskstate

import (
	"encoding/binary"
	"errors"
	"fmt"
	"hash/crc32"
	"io"
)

type walRecord struct {
	typ       byte
	id        string
	owner     string
	token     uint64
	expiresAt int64
	updatedAt int64
	createdAt int64
	payload   []byte
	result    []byte
	reason    string
}

// replay validates records from baseSeq+1. Records already covered by the
// snapshot are validated but not applied. It returns the last valid offset.
func (s *Store) replay(baseSeq, snapshotSeq uint64) (int64, uint64, uint64, error) {
	info, err := s.file.Stat()
	if err != nil {
		return 0, 0, 0, err
	}
	size := info.Size()
	offset := int64(walHeaderSize)
	expected := baseSeq + 1
	lastSeq := baseSeq
	if snapshotSeq > lastSeq {
		lastSeq = snapshotSeq
	}
	var replayed uint64
	hdr := make([]byte, recordHeaderSize)

	for offset < size {
		remaining := size - offset
		if remaining < recordHeaderSize {
			return offset, lastSeq, replayed, nil
		}
		n, err := s.file.ReadAt(hdr, offset)
		if err != nil && !errors.Is(err, io.EOF) {
			return offset, lastSeq, replayed, err
		}
		if n != recordHeaderSize {
			return offset, lastSeq, replayed, nil
		}
		if string(hdr[0:4]) != string(recordMagic[:]) {
			return offset, lastSeq, replayed, nil
		}
		typ := hdr[4]
		if typ < recordCreate || typ > recordCancel || hdr[5] != 0 || hdr[6] != 0 || hdr[7] != 0 {
			return offset, lastSeq, replayed, nil
		}
		seq := binary.LittleEndian.Uint64(hdr[8:16])
		payloadLen := binary.LittleEndian.Uint32(hdr[16:20])
		if payloadLen > replayMaxRecordBytes-recordHeaderSize {
			return offset, lastSeq, replayed, nil
		}
		total := recordHeaderSize + int64(payloadLen)
		if total > remaining {
			return offset, lastSeq, replayed, nil
		}
		payload := make([]byte, int(payloadLen))
		if payloadLen != 0 {
			n, err = s.file.ReadAt(payload, offset+recordHeaderSize)
			if err != nil && !errors.Is(err, io.EOF) {
				return offset, lastSeq, replayed, err
			}
			if n != int(payloadLen) {
				return offset, lastSeq, replayed, nil
			}
		}
		sum := crc32.Update(0, castagnoli, hdr[0:20])
		sum = crc32.Update(sum, castagnoli, payload)
		if sum != binary.LittleEndian.Uint32(hdr[20:24]) {
			return offset, lastSeq, replayed, nil
		}
		if seq <= snapshotSeq {
			// This record is already represented by the snapshot. It can be
			// older than the WAL base when a compaction was interrupted after
			// the snapshot rename but before the WAL truncation.
			if seq >= expected {
				expected = seq + 1
			}
		} else {
			if seq != expected {
				// Tolerate an otherwise valid first post-snapshot record when
				// the old header was lost but the truncation was durable.
				if expected == baseSeq+1 && baseSeq < snapshotSeq && seq == snapshotSeq+1 {
					expected = seq
				}
			}
			if seq != expected {
				return 0, lastSeq, replayed, fmt.Errorf("%w: sequence %d before expected %d at offset %d", ErrCorrupt, seq, expected, offset)
			}
			expected = seq + 1
		}
		if seq > lastSeq {
			lastSeq = seq
		}
		if seq > snapshotSeq {
			rec, err := decodeRecord(typ, payload)
			if err != nil {
				return 0, lastSeq, replayed, fmt.Errorf("%w: record %d: %v", ErrCorrupt, seq, err)
			}
			if err := s.applyRecordLocked(rec); err != nil {
				return 0, lastSeq, replayed, fmt.Errorf("%w: record %d: %v", ErrCorrupt, seq, err)
			}
			replayed++
		}
		offset += total
	}
	return offset, lastSeq, replayed, nil
}

func decodeRecord(typ byte, p []byte) (*walRecord, error) {
	r := &walRecord{typ: typ}
	off := 0
	var ok bool
	if r.id, ok = readString(p, &off); !ok {
		return nil, errors.New("short id")
	}
	switch typ {
	case recordCreate:
		r.createdAt, ok = readVarint(p, &off)
		if !ok {
			return nil, errors.New("short created time")
		}
		r.updatedAt, ok = readVarint(p, &off)
		if !ok {
			return nil, errors.New("short updated time")
		}
		r.payload, ok = readBytes(p, &off)
		if !ok {
			return nil, errors.New("short payload")
		}
	case recordClaim:
		r.owner, ok = readString(p, &off)
		if !ok {
			return nil, errors.New("short owner")
		}
		r.token, ok = readUvarint(p, &off)
		if !ok {
			return nil, errors.New("short token")
		}
		r.expiresAt, ok = readVarint(p, &off)
		if !ok {
			return nil, errors.New("short expiry")
		}
		r.updatedAt, ok = readVarint(p, &off)
		if !ok {
			return nil, errors.New("short updated time")
		}
	case recordRenew:
		r.token, ok = readUvarint(p, &off)
		if !ok {
			return nil, errors.New("short token")
		}
		r.expiresAt, ok = readVarint(p, &off)
		if !ok {
			return nil, errors.New("short expiry")
		}
		r.updatedAt, ok = readVarint(p, &off)
		if !ok {
			return nil, errors.New("short updated time")
		}
	case recordComplete:
		r.token, ok = readUvarint(p, &off)
		if !ok {
			return nil, errors.New("short token")
		}
		r.result, ok = readBytes(p, &off)
		if !ok {
			return nil, errors.New("short result")
		}
		r.updatedAt, ok = readVarint(p, &off)
		if !ok {
			return nil, errors.New("short updated time")
		}
	case recordFail:
		r.token, ok = readUvarint(p, &off)
		if !ok {
			return nil, errors.New("short token")
		}
		r.reason, ok = readString(p, &off)
		if !ok {
			return nil, errors.New("short reason")
		}
		r.updatedAt, ok = readVarint(p, &off)
		if !ok {
			return nil, errors.New("short updated time")
		}
	case recordRelease:
		r.token, ok = readUvarint(p, &off)
		if !ok {
			return nil, errors.New("short token")
		}
		r.updatedAt, ok = readVarint(p, &off)
		if !ok {
			return nil, errors.New("short updated time")
		}
	case recordCancel:
		r.reason, ok = readString(p, &off)
		if !ok {
			return nil, errors.New("short reason")
		}
		r.updatedAt, ok = readVarint(p, &off)
		if !ok {
			return nil, errors.New("short updated time")
		}
	default:
		return nil, errors.New("unknown record type")
	}
	if off != len(p) {
		return nil, errors.New("trailing payload bytes")
	}
	return r, nil
}

func (s *Store) applyRecordLocked(r *walRecord) error {
	tr := s.tasks[r.id]
	switch r.typ {
	case recordCreate:
		if tr != nil {
			return fmt.Errorf("duplicate create for %q", r.id)
		}
		tr = &taskRecord{
			id:        r.id,
			state:     StatePending,
			payload:   append([]byte(nil), r.payload...),
			createdAt: r.createdAt,
			updatedAt: r.updatedAt,
			queued:    true,
		}
		s.tasks[r.id] = tr
		s.order = append(s.order, r.id)
	case recordClaim:
		if tr == nil {
			return fmt.Errorf("claim for unknown task %q", r.id)
		}
		if tr.state.Terminal() {
			return fmt.Errorf("claim for terminal task %q", r.id)
		}
		if tr.token != 0 && r.token <= tr.token {
			return fmt.Errorf("non-monotonic claim token for %q", r.id)
		}
		tr.state = StateLeased
		tr.owner = r.owner
		tr.token = r.token
		tr.expiresAt = r.expiresAt
		tr.updatedAt = r.updatedAt
		tr.queued = false
		if r.token > s.nextToken {
			s.nextToken = r.token
		}
	case recordRenew:
		if tr == nil || tr.state != StateLeased || tr.token != r.token {
			return fmt.Errorf("renew does not match lease for %q", r.id)
		}
		tr.expiresAt = r.expiresAt
		tr.updatedAt = r.updatedAt
	case recordComplete:
		if tr == nil {
			return fmt.Errorf("complete for unknown task %q", r.id)
		}
		if tr.state == StateCompleted && tr.token == r.token && equalBytes(tr.result, r.result) {
			return nil
		}
		if tr.state.Terminal() {
			return fmt.Errorf("complete after terminal state for %q", r.id)
		}
		if tr.state != StateLeased || tr.token != r.token {
			return fmt.Errorf("complete does not match lease for %q", r.id)
		}
		tr.state = StateCompleted
		tr.result = append([]byte(nil), r.result...)
		tr.expiresAt = 0
		tr.updatedAt = r.updatedAt
	case recordFail:
		if tr == nil {
			return fmt.Errorf("fail for unknown task %q", r.id)
		}
		if tr.state == StateFailed && tr.token == r.token && tr.reason == r.reason {
			return nil
		}
		if tr.state.Terminal() {
			return fmt.Errorf("fail after terminal state for %q", r.id)
		}
		if tr.state != StateLeased || tr.token != r.token {
			return fmt.Errorf("fail does not match lease for %q", r.id)
		}
		tr.state = StateFailed
		tr.reason = r.reason
		tr.expiresAt = 0
		tr.updatedAt = r.updatedAt
	case recordRelease:
		if tr == nil {
			return fmt.Errorf("release for unknown task %q", r.id)
		}
		if tr.state == StatePending {
			return nil
		}
		if tr.state.Terminal() {
			return fmt.Errorf("release after terminal state for %q", r.id)
		}
		if tr.token != r.token {
			return fmt.Errorf("release does not match lease for %q", r.id)
		}
		tr.state = StatePending
		tr.owner = ""
		tr.expiresAt = 0
		tr.updatedAt = r.updatedAt
		tr.queued = true
	case recordCancel:
		if tr == nil {
			return fmt.Errorf("cancel for unknown task %q", r.id)
		}
		if tr.state.Terminal() {
			return nil
		}
		tr.state = StateCancelled
		tr.reason = r.reason
		tr.owner = ""
		tr.expiresAt = 0
		tr.updatedAt = r.updatedAt
		tr.queued = false
	default:
		return errors.New("unknown record")
	}
	return nil
}
