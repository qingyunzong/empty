package tsrange

import (
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"sort"
	"sync"
)

const defaultFileName = "tsrange.log"
const defaultCheckpointRecords = 64

// Options configures a persistent Store.
type Options struct {
	// Dir is the directory containing the append-only log. It is created.
	Dir string
	// FileName defaults to tsrange.log inside Dir.
	FileName string
	// CheckpointRecords is the sparse index group size. The default is 64.
	CheckpointRecords int
}

// QueryOptions describes a time interval and optional entity filter.
// The default interval is half-open [Start, End).
type QueryOptions struct {
	Start        int64
	End          int64
	IncludeStart bool
	IncludeEnd   bool
	EntityID     string
}

// Stats is a point-in-time snapshot of store state and index overhead.
type Stats struct {
	Records             uint64
	ValidBytes          int64
	PayloadBytes        int64
	IndexEntries        int
	IndexBytes          int64
	IndexCapacityBytes  int64
	LastTimestamp       int64
	MonotonicTimestamps bool
	Recovery            RecoveryReport
}

// Store is a concurrency-safe persistent time-series interval log.
type Store struct {
	path       string
	file       *os.File
	checkpoint int

	mu            sync.RWMutex
	closed        bool
	writeOffset   int64
	records       uint64
	payloadBytes  int64
	lastTimestamp int64
	hasTimestamp  bool
	ordered       bool
	index         []IndexEntry
	recovery      RecoveryReport
	bufferPool    sync.Pool
}

// Open opens or creates the log, validates every complete frame, repairs a
// torn or corrupt tail by truncating at the last valid frame boundary, and
// rebuilds the sparse index.
func Open(options Options) (*Store, error) {
	if options.Dir == "" {
		return nil, fmt.Errorf("%w: Dir is required", ErrInvalidOptions)
	}
	if options.FileName == "" {
		options.FileName = defaultFileName
	}
	if options.CheckpointRecords <= 0 {
		options.CheckpointRecords = defaultCheckpointRecords
	}
	if options.CheckpointRecords > 1_000_000 {
		return nil, fmt.Errorf("%w: CheckpointRecords must be <= 1000000", ErrInvalidOptions)
	}

	if err := os.MkdirAll(options.Dir, 0o755); err != nil {
		return nil, fmt.Errorf("create data directory %q: %w", options.Dir, err)
	}

	path := filepath.Join(options.Dir, options.FileName)
	file, err := os.OpenFile(path, os.O_RDWR|os.O_CREATE, 0o644)
	if err != nil {
		return nil, fmt.Errorf("open log %q: %w", path, err)
	}

	fileInfo, err := file.Stat()
	if err != nil {
		_ = file.Close()
		return nil, fmt.Errorf("stat log %q: %w", path, err)
	}

	recovery, index, err := scanLog(file, fileInfo.Size(), options.CheckpointRecords)
	if err != nil {
		_ = file.Close()
		return nil, err
	}

	if recovery.TruncatedBytes > 0 {
		if err := file.Truncate(recovery.ValidBytes); err != nil {
			_ = file.Close()
			return nil, fmt.Errorf("truncate damaged tail at %d: %w", recovery.ValidBytes, err)
		}
		if err := file.Sync(); err != nil {
			_ = file.Close()
			return nil, fmt.Errorf("sync repaired log: %w", err)
		}
	}

	return &Store{
		path:          path,
		file:          file,
		checkpoint:    options.CheckpointRecords,
		writeOffset:   recovery.ValidBytes,
		records:       recovery.ValidRecords,
		payloadBytes:  recovery.PayloadBytes,
		lastTimestamp: recovery.LastTimestamp,
		hasTimestamp:  recovery.ValidRecords > 0,
		ordered:       recovery.Ordered,
		index:         index,
		recovery:      recovery,
		bufferPool: sync.Pool{New: func() any {
			return make([]byte, 0, 128<<10)
		}},
	}, nil
}

// Path returns the absolute or relative log path supplied to Open.
func (s *Store) Path() string {
	return s.path
}

// Append appends one validated frame and returns its monotonic commit sequence.
// Multiple goroutines may call Append concurrently; commits are serialized.
func (s *Store) Append(record Record) (uint64, error) {
	if err := validateRecord(record); err != nil {
		return 0, err
	}

	s.mu.Lock()
	defer s.mu.Unlock()
	if s.closed {
		return 0, ErrClosed
	}

	sequence := s.records + 1
	payloadLength := recordEncodedSize(record)
	frame := make([]byte, frameLength(payloadLength))
	if err := encodeFrame(frame, sequence, record); err != nil {
		return 0, err
	}

	offset := s.writeOffset
	if err := writeAtFull(s.file, frame, offset); err != nil {
		_ = s.file.Truncate(offset)
		return 0, fmt.Errorf("append frame %d at offset %d: %w", sequence, offset, err)
	}

	s.writeOffset = offset + int64(len(frame))
	s.records = sequence
	s.payloadBytes += int64(payloadLength)
	if s.hasTimestamp && record.Timestamp < s.lastTimestamp {
		s.ordered = false
	}
	s.lastTimestamp = record.Timestamp
	s.hasTimestamp = true

	if (sequence-1)%uint64(s.checkpoint) == 0 {
		s.index = append(s.index, IndexEntry{
			Timestamp: record.Timestamp,
			Offset:    offset,
		})
	}

	return sequence, nil
}

// AppendSync appends a record and fsyncs the log before returning.
func (s *Store) AppendSync(record Record) (uint64, error) {
	sequence, err := s.Append(record)
	if err != nil {
		return 0, err
	}
	if err := s.Sync(); err != nil {
		return sequence, err
	}
	return sequence, nil
}

// Sync flushes written log bytes to stable storage.
func (s *Store) Sync() error {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.closed {
		return ErrClosed
	}
	return s.file.Sync()
}

// Close syncs and closes the underlying log. It is safe to call once.
func (s *Store) Close() error {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.closed {
		return nil
	}
	s.closed = true

	syncErr := s.file.Sync()
	closeErr := s.file.Close()
	return errors.Join(syncErr, closeErr)
}

// Stats returns current counters and sparse-index space usage.
func (s *Store) Stats() Stats {
	s.mu.RLock()
	defer s.mu.RUnlock()
	return Stats{
		Records:             s.records,
		ValidBytes:          s.writeOffset,
		PayloadBytes:        s.payloadBytes,
		IndexEntries:        len(s.index),
		IndexBytes:          indexBytes(s.index),
		IndexCapacityBytes:  indexCapacityBytes(s.index),
		LastTimestamp:       s.lastTimestamp,
		MonotonicTimestamps: s.ordered,
		Recovery:            s.recovery,
	}
}

// QueryRange returns records with Start <= Timestamp < End.
func (s *Store) QueryRange(start, end int64) ([]Record, error) {
	return s.Query(QueryOptions{Start: start, End: end, IncludeStart: true})
}

// QueryRangeInclusive returns records with Start <= Timestamp <= End.
func (s *Store) QueryRangeInclusive(start, end int64) ([]Record, error) {
	return s.Query(QueryOptions{Start: start, End: end, IncludeStart: true, IncludeEnd: true})
}

// QueryEntityRange returns half-open time-range records for one EntityID.
func (s *Store) QueryEntityRange(entityID string, start, end int64) ([]Record, error) {
	return s.Query(QueryOptions{Start: start, End: end, IncludeStart: true, EntityID: entityID})
}

// Query executes a time-interval query. The fast sparse-index path requires
// the documented non-decreasing timestamp append order; otherwise it performs
// a correct full-log scan and sorts the result.
func (s *Store) Query(query QueryOptions) ([]Record, error) {
	if query.End < query.Start {
		return nil, fmt.Errorf("%w: end %d is before start %d", ErrInvalidOptions, query.End, query.Start)
	}
	if query.Start == query.End && !query.IncludeStart && !query.IncludeEnd {
		return []Record{}, nil
	}

	s.mu.RLock()
	defer s.mu.RUnlock()
	if s.closed {
		return nil, ErrClosed
	}

	var logBytes []byte
	if s.ordered && len(s.index) > 0 {
		startOffset, endOffset := queryBounds(s.index, s.writeOffset, query)
		if endOffset <= startOffset {
			return []Record{}, nil
		}
		logBytes = s.acquireQueryBuffer(int(endOffset - startOffset))
		defer s.releaseQueryBuffer(logBytes)
		if _, err := readAtFull(s.file, logBytes, startOffset); err != nil {
			return nil, fmt.Errorf("read query range [%d,%d): %w", startOffset, endOffset, err)
		}
	} else {
		logBytes = s.acquireQueryBuffer(int(s.writeOffset))
		defer s.releaseQueryBuffer(logBytes)
		if _, err := readAtFull(s.file, logBytes, 0); err != nil {
			return nil, fmt.Errorf("read full log: %w", err)
		}
	}

	records, err := parseQueryBuffer(logBytes, query)
	if err != nil {
		return nil, err
	}

	if !s.ordered {
		sort.SliceStable(records, func(i, j int) bool {
			return records[i].Timestamp < records[j].Timestamp
		})
	}
	return records, nil
}

func (s *Store) acquireQueryBuffer(size int) []byte {
	if value := s.bufferPool.Get(); value != nil {
		if buffer, ok := value.([]byte); ok {
			if cap(buffer) >= size {
				return buffer[:size]
			}
			s.bufferPool.Put(buffer[:0])
		}
	}
	return make([]byte, size)
}

func (s *Store) releaseQueryBuffer(buffer []byte) {
	if cap(buffer) <= 1<<20 {
		s.bufferPool.Put(buffer[:0])
	}
}

func parseQueryBuffer(buffer []byte, query QueryOptions) ([]Record, error) {
	minimumFrameSize := headerSize + minPayloadSize + crcSize
	records := make([]Record, 0, len(buffer)/minimumFrameSize+1)
	position := 0

	for position < len(buffer) {
		if len(buffer)-position < headerSize {
			return nil, fmt.Errorf("%w: %d trailing bytes at buffer offset %d", ErrCorruptFrame, len(buffer)-position, position)
		}

		header := buffer[position : position+headerSize]
		parsedHeader, err := parseFrameHeader(header)
		if err != nil {
			return nil, fmt.Errorf("frame at buffer offset %d: %w", position, err)
		}

		payloadLength := parsedHeader.PayloadLength
		totalLength := frameLength(payloadLength)
		if position+totalLength > len(buffer) {
			return nil, fmt.Errorf("%w: frame at buffer offset %d exceeds available bytes", ErrCorruptFrame, position)
		}

		payloadStart := position + headerSize
		payloadEnd := payloadStart + payloadLength
		payload := buffer[payloadStart:payloadEnd]

		record, err := decodeRecord(payload)
		if err != nil {
			return nil, fmt.Errorf("decode frame at log offset %d: %w", position, err)
		}
		if record.Timestamp != parsedHeader.Timestamp {
			return nil, fmt.Errorf("%w: timestamp mismatch in frame at offset %d", ErrCorruptFrame, position)
		}

		if timestampMatches(record.Timestamp, query) && (query.EntityID == "" || record.EntityID == query.EntityID) {
			records = append(records, record)
		}

		position += totalLength
	}

	return records, nil
}

func writeAtFull(file *os.File, destination []byte, offset int64) error {
	for len(destination) > 0 {
		writeCount, err := file.WriteAt(destination, offset)
		if writeCount > 0 {
			destination = destination[writeCount:]
			offset += int64(writeCount)
		}
		if err != nil {
			return err
		}
		if writeCount == 0 {
			return io.ErrShortWrite
		}
	}
	return nil
}
