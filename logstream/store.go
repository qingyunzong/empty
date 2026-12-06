package logstream

import (
	"bytes"
	"compress/gzip"
	"encoding/binary"
	"fmt"
	"io"
	"sort"
	"sync"
	"time"
)

// ObjectStore is the minimal object-storage interface used by the chunk
// state machine. The standard-library MemoryObjectStore is useful for tests
// and embedded deployments; a production adapter can wrap S3, GCS, OSS, etc.
type ObjectStore interface {
	PutObject(key string, data []byte) error
	GetObject(key string) ([]byte, error)
}

// MemoryObjectStore is a concurrency-safe in-memory object store.
type MemoryObjectStore struct {
	mu      sync.RWMutex
	objects map[string][]byte
}

// NewMemoryObjectStore creates an empty in-memory object store.
func NewMemoryObjectStore() *MemoryObjectStore {
	return &MemoryObjectStore{objects: make(map[string][]byte)}
}

// PutObject stores an independent copy of data.
func (s *MemoryObjectStore) PutObject(key string, data []byte) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	stored := append([]byte(nil), data...)
	s.objects[key] = stored
	return nil
}

// GetObject returns a copy of the stored object.
func (s *MemoryObjectStore) GetObject(key string) ([]byte, error) {
	s.mu.RLock()
	defer s.mu.RUnlock()
	data, ok := s.objects[key]
	if !ok {
		return nil, fmt.Errorf("%w: object %q not found", ErrObjectStore, key)
	}
	return append([]byte(nil), data...), nil
}

// Keys returns all object keys in lexicographic order.
func (s *MemoryObjectStore) Keys() []string {
	s.mu.RLock()
	defer s.mu.RUnlock()
	keys := make([]string, 0, len(s.objects))
	for key := range s.objects {
		keys = append(keys, key)
	}
	sort.Strings(keys)
	return keys
}

const maxRecordLineBytes = 256 << 20

func writeRecord(writer io.Writer, entry Entry) error {
	entry = entry.normalized()

	var timestamp [8]byte
	binary.BigEndian.PutUint64(timestamp[:], uint64(entry.Timestamp.UnixNano()))
	if _, err := writer.Write(timestamp[:]); err != nil {
		return err
	}

	line := []byte(entry.Line)
	if len(line) > mathMaxUint32 {
		return fmt.Errorf("%w: log line exceeds uint32 length", ErrInvalidConfig)
	}
	var length [4]byte
	binary.BigEndian.PutUint32(length[:], uint32(len(line)))
	if _, err := writer.Write(length[:]); err != nil {
		return err
	}
	if len(line) > 0 {
		if _, err := writer.Write(line); err != nil {
			return err
		}
	}
	return nil
}

const mathMaxUint32 = 1<<32 - 1

// encodeChunkEntries compresses already ordered records with gzip. The binary
// record framing preserves UTC nanosecond timestamps and arbitrary line bytes.
func encodeChunkEntries(entries []Entry) ([]byte, error) {
	var buffer bytes.Buffer
	writer, err := gzip.NewWriterLevel(&buffer, gzip.DefaultCompression)
	if err != nil {
		return nil, err
	}
	for _, entry := range entries {
		if err := writeRecord(writer, entry); err != nil {
			_ = writer.Close()
			return nil, err
		}
	}
	if err := writer.Close(); err != nil {
		return nil, err
	}
	return append([]byte(nil), buffer.Bytes()...), nil
}

// decodeChunkEntries decompresses and decodes an immutable chunk payload.
func decodeChunkEntries(data []byte) ([]Entry, error) {
	reader, err := gzip.NewReader(bytes.NewReader(data))
	if err != nil {
		return nil, fmt.Errorf("open gzip chunk: %w", err)
	}
	defer func() { _ = reader.Close() }()

	entries := make([]Entry, 0)
	for {
		var timestampBytes [8]byte
		if _, err := io.ReadFull(reader, timestampBytes[:]); err != nil {
			if err == io.EOF {
				break
			}
			return nil, fmt.Errorf("read chunk timestamp: %w", err)
		}

		var lengthBytes [4]byte
		if _, err := io.ReadFull(reader, lengthBytes[:]); err != nil {
			return nil, fmt.Errorf("read chunk line length: %w", err)
		}
		lineLength := binary.BigEndian.Uint32(lengthBytes[:])
		if lineLength > maxRecordLineBytes {
			return nil, fmt.Errorf("chunk line length %d exceeds limit", lineLength)
		}

		line := make([]byte, lineLength)
		if lineLength > 0 {
			if _, err := io.ReadFull(reader, line); err != nil {
				return nil, fmt.Errorf("read chunk line: %w", err)
			}
		}

		timestamp := time.Unix(0, int64(binary.BigEndian.Uint64(timestampBytes[:]))).UTC()
		entries = append(entries, Entry{
			Timestamp: timestamp,
			Line:      string(line),
		})
	}
	return entries, nil
}
