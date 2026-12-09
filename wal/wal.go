// Package wal implements a framed write-ahead rollback log with checksummed
// records, durable commit/rollback markers, tail-tolerant scanning, and
// transaction recovery classification.
package wal

import (
	"encoding/binary"
	"errors"
	"fmt"
	"hash/crc32"
	"io"
	"os"
	"path/filepath"
	"sync"
)

// FileName is the default WAL file inside a data directory.
const FileName = "wal.log"

// Log is a concurrency-safe append-only WAL.
type Log struct {
	dir     string
	path    string
	file    *os.File
	mu      sync.Mutex
	nextLSN uint64
	closed  bool
}

// Open opens or creates dir/wal.log and resumes LSN numbering after the last
// valid record. A caller should run RecoverDir before opening a live store.
func Open(dir string) (*Log, error) {
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return nil, fmt.Errorf("wal: create directory: %w", err)
	}
	path := filepath.Join(dir, FileName)
	file, err := os.OpenFile(path, os.O_RDWR|os.O_CREATE|os.O_APPEND, 0o644)
	if err != nil {
		return nil, fmt.Errorf("wal: open %s: %w", path, err)
	}

	records, scanErr := ReadAll(path)
	if scanErr != nil && !errors.Is(scanErr, ErrTruncated) {
		_ = file.Close()
		return nil, scanErr
	}
	var nextLSN uint64 = 1
	for _, record := range records {
		if record.LSN >= nextLSN {
			nextLSN = record.LSN + 1
		}
	}
	return &Log{dir: dir, path: path, file: file, nextLSN: nextLSN}, nil
}

// Dir returns the log directory.
func (l *Log) Dir() string { return l.dir }

// Path returns the WAL file path.
func (l *Log) Path() string { return l.path }

// Sync flushes written log frames to stable storage.
func (l *Log) Sync() error {
	l.mu.Lock()
	defer l.mu.Unlock()
	if l.closed {
		return errors.New("wal: log closed")
	}
	if err := l.file.Sync(); err != nil {
		return fmt.Errorf("wal: sync: %w", err)
	}
	return nil
}

// Close flushes and closes the underlying file.
func (l *Log) Close() error {
	l.mu.Lock()
	defer l.mu.Unlock()
	if l.closed {
		return nil
	}
	l.closed = true
	if err := l.file.Sync(); err != nil {
		_ = l.file.Close()
		return fmt.Errorf("wal: close sync: %w", err)
	}
	if err := l.file.Close(); err != nil {
		return fmt.Errorf("wal: close: %w", err)
	}
	return nil
}

// Append writes a record with an assigned LSN. Non-terminal mutation frames
// are written before the caller updates memory; Commit and Rollback also sync.
func (l *Log) Append(record Record, durable bool) (uint64, error) {
	l.mu.Lock()
	defer l.mu.Unlock()
	if l.closed {
		return 0, errors.New("wal: log closed")
	}
	record.LSN = l.nextLSN
	l.nextLSN++
	frame := encodeFrame(record)
	if _, err := l.file.Write(frame); err != nil {
		return 0, fmt.Errorf("wal: append record %d: %w", record.LSN, err)
	}
	if durable {
		if err := l.file.Sync(); err != nil {
			return record.LSN, fmt.Errorf("wal: sync record %d: %w", record.LSN, err)
		}
	}
	return record.LSN, nil
}

// Begin appends a transaction begin marker.
func (l *Log) Begin(txnID string) (uint64, error) {
	return l.Append(Record{Type: TypeBegin, TxnID: txnID}, false)
}

// Put appends a before/after image for a key put.
func (l *Log) Put(txnID, key string, value, oldValue []byte, oldExists bool) (uint64, error) {
	return l.Append(Record{
		Type:      TypePut,
		TxnID:     txnID,
		Key:       key,
		Value:     append([]byte(nil), value...),
		OldValue:  append([]byte(nil), oldValue...),
		OldExists: oldExists,
	}, false)
}

// Delete appends the previous image needed to undo a deletion.
func (l *Log) Delete(txnID, key string, oldValue []byte, oldExists bool) (uint64, error) {
	return l.Append(Record{
		Type:      TypeDelete,
		TxnID:     txnID,
		Key:       key,
		OldValue:  append([]byte(nil), oldValue...),
		OldExists: oldExists,
	}, false)
}

// Commit appends and durably flushes the commit marker.
func (l *Log) Commit(txnID string) (uint64, error) {
	return l.Append(Record{Type: TypeCommit, TxnID: txnID}, true)
}

// Rollback appends and durably flushes the rollback marker.
func (l *Log) Rollback(txnID string) (uint64, error) {
	return l.Append(Record{Type: TypeRollback, TxnID: txnID}, true)
}

// ReadAll scans a WAL file. Valid complete records are returned even when the
// trailing frame is truncated by a crash; in that case the returned error
// wraps ErrTruncated.
func ReadAll(path string) ([]Record, error) {
	file, err := os.Open(path)
	if err != nil {
		if os.IsNotExist(err) {
			return nil, nil
		}
		return nil, fmt.Errorf("wal: open %s: %w", path, err)
	}
	defer file.Close()

	records := make([]Record, 0)
	var truncated bool
	header := make([]byte, 12)
	for {
		_, readErr := io.ReadFull(file, header)
		if errors.Is(readErr, io.EOF) {
			break
		}
		if errors.Is(readErr, io.ErrUnexpectedEOF) {
			truncated = true
			break
		}
		if readErr != nil {
			return records, fmt.Errorf("wal: read frame header: %w", readErr)
		}
		if string(header[:4]) != frameMagic {
			return records, fmt.Errorf("%w: bad frame magic", ErrCorrupt)
		}
		payloadLength := int(binary.BigEndian.Uint32(header[4:8]))
		checksum := binary.BigEndian.Uint32(header[8:12])
		if payloadLength <= 0 || payloadLength > maxPayloadSize {
			return records, fmt.Errorf("%w: invalid payload length %d", ErrCorrupt, payloadLength)
		}
		payload := make([]byte, payloadLength)
		_, readErr = io.ReadFull(file, payload)
		if errors.Is(readErr, io.ErrUnexpectedEOF) || errors.Is(readErr, io.EOF) {
			truncated = true
			break
		}
		if readErr != nil {
			return records, fmt.Errorf("wal: read frame payload: %w", readErr)
		}
		if crc32.ChecksumIEEE(payload) != checksum {
			return records, fmt.Errorf("%w: checksum mismatch", ErrCorrupt)
		}
		record, err := decodePayload(payload)
		if err != nil {
			return records, err
		}
		records = append(records, record)
	}
	if truncated {
		return records, fmt.Errorf("wal: %w", ErrTruncated)
	}
	return records, nil
}

// AppendRawFrame is intended for crash-tail tests and recovery tooling.
func AppendRawFrame(path string, frame []byte) error {
	file, err := os.OpenFile(path, os.O_WRONLY|os.O_APPEND, 0o644)
	if err != nil {
		return err
	}
	defer file.Close()
	_, err = file.Write(frame)
	return err
}

// RawFrame returns an encoded frame for use by crash tests.
func RawFrame(record Record) []byte {
	return encodeFrame(record)
}
