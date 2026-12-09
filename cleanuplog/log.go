// Package cleanuplog implements the append-only causal log for TTL cleanup
// decisions.
//
// Every batch is fsynced before the corresponding hierarchical manifest or
// segment mutation is considered complete. Recovery scans the frames, discards
// a torn final write, and reconstructs the next sequence.
package cleanuplog

import (
	"encoding/binary"
	"encoding/json"
	"errors"
	"fmt"
	"hash/crc32"
	"io"
	"os"
	"path/filepath"
	"sync"
	"time"
)

const (
	// KindBatch is a durable physical-reclamation decision.
	KindBatch uint8 = 1
	// KindCompleted records that a batch's manifest and physical sweep are durable.
	KindCompleted uint8 = 2

	maxFramePayload = 64 << 20
)

// Item identifies one exact version selected for physical reclamation.
type Item struct {
	Key               string `json:"key"`
	Version           uint64 `json:"version"`
	Layer             string `json:"layer,omitempty"`
	ExpiresAtUnixNano int64  `json:"expires_at_unix_nano,omitempty"`
	Digest            string `json:"digest,omitempty"`
}

// Record is one ordered cleanup-log event.
type Record struct {
	Seq               uint64 `json:"seq"`
	Kind              uint8  `json:"kind"`
	BatchSeq          uint64 `json:"batch_seq,omitempty"`
	BatchID           string `json:"batch_id,omitempty"`
	Logical           uint64 `json:"logical,omitempty"`
	ManifestRevision  uint64 `json:"manifest_revision,omitempty"`
	CreatedAtUnixNano int64  `json:"created_at_unix_nano"`
	Items             []Item `json:"items,omitempty"`
}

// Log is a single-writer, fsync-per-record cleanup WAL.
type Log struct {
	path    string
	mu      sync.Mutex
	file    *os.File
	nextSeq uint64
	closed  bool
}

// Open opens or creates the log and repairs a torn tail.
func Open(path string) (*Log, error) {
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		return nil, err
	}

	records, validEnd, err := readRecords(path)
	if err != nil {
		return nil, err
	}

	info, err := os.Stat(path)
	if err != nil && !errors.Is(err, os.ErrNotExist) {
		return nil, err
	}
	if err == nil && info.Size() > validEnd {
		repair, err := os.OpenFile(path, os.O_RDWR, 0o644)
		if err != nil {
			return nil, err
		}
		if err := repair.Truncate(validEnd); err != nil {
			_ = repair.Close()
			return nil, err
		}
		if err := repair.Sync(); err != nil {
			_ = repair.Close()
			return nil, err
		}
		if err := repair.Close(); err != nil {
			return nil, err
		}
	}

	file, err := os.OpenFile(path, os.O_RDWR|os.O_CREATE|os.O_APPEND, 0o644)
	if err != nil {
		return nil, err
	}

	nextSeq := uint64(1)
	for _, record := range records {
		if record.Seq >= nextSeq {
			nextSeq = record.Seq + 1
		}
	}

	return &Log{path: path, file: file, nextSeq: nextSeq}, nil
}

// Append assigns the next causal sequence, encodes and durably writes a record.
func (l *Log) Append(record Record) (Record, error) {
	l.mu.Lock()
	defer l.mu.Unlock()
	if l.closed {
		return Record{}, os.ErrClosed
	}

	record.Seq = l.nextSeq
	if record.Kind == 0 {
		record.Kind = KindBatch
	}
	if record.CreatedAtUnixNano == 0 {
		record.CreatedAtUnixNano = time.Now().UnixNano()
	}
	if record.Kind == KindBatch && record.BatchID == "" {
		record.BatchID = fmt.Sprintf("cleanup-%016x", record.Seq)
	}

	payload, err := json.Marshal(record)
	if err != nil {
		return Record{}, err
	}
	if len(payload) > maxFramePayload {
		return Record{}, fmt.Errorf("cleanuplog: payload %d exceeds limit %d", len(payload), maxFramePayload)
	}

	frame := make([]byte, 8+len(payload))
	binary.BigEndian.PutUint32(frame[0:4], uint32(len(payload)))
	binary.BigEndian.PutUint32(frame[4:8], crc32.ChecksumIEEE(payload))
	copy(frame[8:], payload)

	if err := writeAll(l.file, frame); err != nil {
		return Record{}, err
	}
	if err := l.file.Sync(); err != nil {
		return Record{}, err
	}

	l.nextSeq++
	return record, nil
}

// ReadAll returns all complete, checksum-valid records in causal order.
func (l *Log) ReadAll() ([]Record, error) {
	l.mu.Lock()
	defer l.mu.Unlock()
	records, _, err := readRecords(l.path)
	return records, err
}

// Path returns the log path.
func (l *Log) Path() string { return l.path }

// Close flushes and closes the underlying file.
func (l *Log) Close() error {
	l.mu.Lock()
	defer l.mu.Unlock()
	if l.closed {
		return nil
	}
	l.closed = true
	return l.file.Close()
}

func readRecords(path string) ([]Record, int64, error) {
	file, err := os.Open(path)
	if err != nil {
		if errors.Is(err, os.ErrNotExist) {
			return nil, 0, nil
		}
		return nil, 0, err
	}
	defer file.Close()

	var records []Record
	var validEnd int64

	for {
		var header [8]byte
		n, err := io.ReadFull(file, header[:])
		if errors.Is(err, io.EOF) && n == 0 {
			break
		}
		if err != nil {
			// A partial header is a torn append and ends the valid prefix.
			break
		}

		payloadLength := binary.BigEndian.Uint32(header[0:4])
		expectedCRC := binary.BigEndian.Uint32(header[4:8])
		if payloadLength == 0 || payloadLength > maxFramePayload {
			return nil, validEnd, fmt.Errorf("cleanuplog: invalid payload length %d at offset %d", payloadLength, validEnd)
		}

		payload := make([]byte, payloadLength)
		if _, err := io.ReadFull(file, payload); err != nil {
			break
		}
		if crc32.ChecksumIEEE(payload) != expectedCRC {
			break
		}

		var record Record
		if err := json.Unmarshal(payload, &record); err != nil {
			return nil, validEnd, fmt.Errorf("cleanuplog: decode record at offset %d: %w", validEnd, err)
		}

		validEnd += int64(8 + payloadLength)
		records = append(records, record)
	}

	return records, validEnd, nil
}

func writeAll(file *os.File, data []byte) error {
	for len(data) > 0 {
		n, err := file.Write(data)
		if err != nil {
			return err
		}
		if n <= 0 {
			return io.ErrShortWrite
		}
		data = data[n:]
	}
	return nil
}
