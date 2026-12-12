package taskstate

import (
	"encoding/binary"
	"errors"
	"fmt"
	"hash/crc32"
	"os"
	"path/filepath"
)

const snapshotHeaderSize = 40

var snapshotMagic = [8]byte{'T', 'A', 'S', 'K', 'S', 'N', 'P', '1'}

func snapshotPath(walPath string) string {
	return walPath + ".snapshot"
}

func loadSnapshot(walPath string) (uint64, []*taskRecord, error) {
	data, err := os.ReadFile(snapshotPath(walPath))
	if errors.Is(err, os.ErrNotExist) {
		return 0, nil, nil
	}
	if err != nil {
		return 0, nil, err
	}
	if len(data) < snapshotHeaderSize {
		return 0, nil, fmt.Errorf("%w: short snapshot header", ErrCorrupt)
	}
	if string(data[0:8]) != string(snapshotMagic[:]) {
		return 0, nil, fmt.Errorf("%w: bad snapshot magic", ErrCorrupt)
	}
	seq := binary.LittleEndian.Uint64(data[8:16])
	count := binary.LittleEndian.Uint64(data[16:24])
	bodyLen := binary.LittleEndian.Uint64(data[24:32])
	wantCRC := binary.LittleEndian.Uint32(data[32:36])
	body := data[snapshotHeaderSize:]
	if bodyLen != uint64(len(body)) {
		return 0, nil, fmt.Errorf("%w: snapshot length %d, body %d", ErrCorrupt, bodyLen, len(body))
	}
	sum := crc32.Update(0, castagnoli, data[0:32])
	sum = crc32.Update(sum, castagnoli, body)
	if sum != wantCRC {
		return 0, nil, fmt.Errorf("%w: snapshot checksum", ErrCorrupt)
	}
	if count > uint64(len(body))+1 {
		return 0, nil, fmt.Errorf("%w: impossible snapshot count %d", ErrCorrupt, count)
	}

	records := make([]*taskRecord, 0, int(count))
	off := 0
	for i := uint64(0); i < count; i++ {
		tr, ok := decodeSnapshotTask(body, &off)
		if !ok {
			return 0, nil, fmt.Errorf("%w: snapshot task %d", ErrCorrupt, i)
		}
		records = append(records, tr)
	}
	if off != len(body) {
		return 0, nil, fmt.Errorf("%w: trailing snapshot bytes", ErrCorrupt)
	}
	return seq, records, nil
}

func decodeSnapshotTask(body []byte, off *int) (*taskRecord, bool) {
	id, ok := readString(body, off)
	if !ok || *off >= len(body) {
		return nil, false
	}
	state := State(body[*off])
	*off++
	if state < StatePending || state > StateCancelled {
		return nil, false
	}
	payload, ok := readBytes(body, off)
	if !ok {
		return nil, false
	}
	owner, ok := readString(body, off)
	if !ok {
		return nil, false
	}
	token, ok := readUvarint(body, off)
	if !ok {
		return nil, false
	}
	expiresAt, ok := readVarint(body, off)
	if !ok {
		return nil, false
	}
	result, ok := readBytes(body, off)
	if !ok {
		return nil, false
	}
	reason, ok := readString(body, off)
	if !ok {
		return nil, false
	}
	createdAt, ok := readVarint(body, off)
	if !ok {
		return nil, false
	}
	updatedAt, ok := readVarint(body, off)
	if !ok {
		return nil, false
	}
	return &taskRecord{
		id:        id,
		state:     state,
		payload:   payload,
		owner:     owner,
		token:     token,
		expiresAt: expiresAt,
		result:    result,
		reason:    reason,
		createdAt: createdAt,
		updatedAt: updatedAt,
	}, true
}

func (s *Store) encodeSnapshotLocked() ([]byte, uint64) {
	var body []byte
	for _, id := range s.order {
		tr := s.tasks[id]
		if tr == nil {
			continue
		}
		body = appendString(body, tr.id)
		body = append(body, byte(tr.state))
		body = appendBytes(body, tr.payload)
		body = appendString(body, tr.owner)
		body = binary.AppendUvarint(body, tr.token)
		body = binary.AppendVarint(body, tr.expiresAt)
		body = appendBytes(body, tr.result)
		body = appendString(body, tr.reason)
		body = binary.AppendVarint(body, tr.createdAt)
		body = binary.AppendVarint(body, tr.updatedAt)
	}
	return body, s.seq
}

func writeSnapshot(walPath string, seq uint64, body []byte) error {
	var hdr [snapshotHeaderSize]byte
	copy(hdr[0:8], snapshotMagic[:])
	binary.LittleEndian.PutUint64(hdr[8:16], seq)
	binary.LittleEndian.PutUint64(hdr[16:24], uint64(countSnapshotTasks(body)))
	binary.LittleEndian.PutUint64(hdr[24:32], uint64(len(body)))
	sum := crc32.Update(0, castagnoli, hdr[0:32])
	sum = crc32.Update(sum, castagnoli, body)
	binary.LittleEndian.PutUint32(hdr[32:36], sum)

	final := snapshotPath(walPath)
	tmp := final + ".tmp"
	f, err := os.OpenFile(tmp, os.O_RDWR|os.O_CREATE|os.O_TRUNC, 0o600)
	if err != nil {
		return err
	}
	ok := false
	defer func() {
		if !ok {
			_ = f.Close()
			_ = os.Remove(tmp)
		}
	}()
	if _, err := f.Write(hdr[:]); err != nil {
		return err
	}
	if _, err := f.Write(body); err != nil {
		return err
	}
	if err := syncData(f); err != nil {
		return err
	}
	if err := f.Close(); err != nil {
		return err
	}
	if err := os.Rename(tmp, final); err != nil {
		return err
	}
	ok = true
	return syncDir(filepath.Clean(final))
}

// countSnapshotTasks parses task boundaries without allocating task records.
func countSnapshotTasks(body []byte) int {
	off := 0
	count := 0
	for off < len(body) {
		if _, ok := readString(body, &off); !ok {
			return count
		}
		if off >= len(body) {
			return count
		}
		off++
		if _, ok := readBytes(body, &off); !ok {
			return count
		}
		if _, ok := readString(body, &off); !ok {
			return count
		}
		var ok bool
		if _, ok = readUvarint(body, &off); !ok {
			return count
		}
		if _, ok = readVarint(body, &off); !ok {
			return count
		}
		if _, ok = readBytes(body, &off); !ok {
			return count
		}
		if _, ok = readString(body, &off); !ok {
			return count
		}
		if _, ok = readVarint(body, &off); !ok {
			return count
		}
		if _, ok = readVarint(body, &off); !ok {
			return count
		}
		count++
	}
	return count
}

// Compact writes a full snapshot and removes the WAL prefix it supersedes.
// Mutations are paused for the duration of the operation.
func (s *Store) Compact() error {
	s.opMu.Lock()
	defer s.opMu.Unlock()

	s.mu.Lock()
	if err := s.ensureOpenLocked(); err != nil {
		s.mu.Unlock()
		return err
	}
	s.sealLocked()
	for s.writerBusy || len(s.queue) != 0 {
		if s.failed != nil {
			err := s.failed
			s.mu.Unlock()
			return err
		}
		s.idleCond.Wait()
	}
	if s.failed != nil {
		err := s.failed
		s.mu.Unlock()
		return err
	}

	body, seq := s.encodeSnapshotLocked()
	s.mu.Unlock()

	if err := writeSnapshot(s.path, seq, body); err != nil {
		return err
	}

	s.mu.Lock()
	defer s.mu.Unlock()
	s.snapshotSeq = seq
	var hdr [walHeaderSize]byte
	copy(hdr[0:8], walMagic[:])
	putUint64(hdr[8:16], seq)
	if _, err := s.file.WriteAt(hdr[:], 0); err != nil {
		s.failed = err
		return err
	}
	if err := syncData(s.file); err != nil {
		s.failed = err
		return err
	}
	if err := s.file.Truncate(walHeaderSize); err != nil {
		s.failed = err
		return err
	}
	if err := syncData(s.file); err != nil {
		s.failed = err
		return err
	}
	if _, err := s.file.Seek(walHeaderSize, 0); err != nil {
		s.failed = err
		return err
	}
	s.walBytes.Store(walHeaderSize)
	return nil
}
