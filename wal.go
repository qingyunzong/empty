package wal

import (
	"errors"
	"io"
	"os"
	"sync"
)

// Config configures a fixed-size circular WAL file.
type Config struct {
	// Path is the WAL file path. A new file is created with mode 0o644.
	Path string

	// Capacity is the circular data-region capacity in bytes for a new file.
	// Existing files use their durable superblock/geometry. Zero selects 1 MiB.
	Capacity int64

	// MaxPayload rejects oversized Append payloads. Zero selects 1 MiB.
	MaxPayload int

	// Durable calls fsync after every Append and wrap anchor update.
	// It provides real power-loss durability but is intentionally off for the
	// high-throughput in-process/crash-recovery benchmark; call Sync explicitly.
	Durable bool

	// SyncOnWrap fsyncs the cycle anchor and preceding dirty data before the
	// ring reuses the old cycle's physical interval. It is a weaker barrier
	// than Durable because ordinary appends are not individually fsynced.
	SyncOnWrap bool
}

// State is a concurrency-safe snapshot of writer positioning.
type State struct {
	Cycle       uint64
	NextSeq     uint64
	WriteOffset int64
	Capacity    int64
	Closed      bool
}

// WAL is a concurrency-safe circular write-ahead log writer.
type WAL struct {
	config Config
	file   *os.File

	mu       sync.Mutex
	cycle    uint64
	nextSeq  uint64
	pos      int64
	capacity int64
	sbSeq    uint64
	buf      []byte
	closed   bool
	report   *Report
}

// Open opens or creates a circular WAL and positions the writer at the end of
// the validated current-generation prefix. It returns the recovery report as
// well; OpenWithReport is the explicit form.
func Open(config Config) (*WAL, error) {
	writer, _, err := OpenWithReport(config)
	return writer, err
}

// New is a shorthand for Open with a path and ring data capacity.
func New(path string, capacity int64) (*WAL, error) {
	return Open(Config{Path: path, Capacity: capacity})
}

// Write appends p as one framed record and implements io.Writer.
func (w *WAL) Write(p []byte) (int, error) {
	if _, err := w.Append(p); err != nil {
		return 0, err
	}
	return len(p), nil
}

// OpenWithReport opens the WAL and returns both the writer and its recovery
// report. The report's Records may be replayed before further appends.
func OpenWithReport(config Config) (*WAL, *Report, error) {
	if config.Path == "" {
		return nil, nil, ErrPathRequired
	}
	if config.Capacity == 0 {
		config.Capacity = defaultCapacity
	}
	if config.Capacity < minCapacity {
		return nil, nil, ErrCapacityTooSmall
	}
	if config.MaxPayload == 0 {
		config.MaxPayload = defaultMaxPayload
	}
	if config.MaxPayload > maxAllowedPayload {
		return nil, nil, ErrPayloadTooLarge
	}

	file, err := os.OpenFile(config.Path, os.O_RDWR|os.O_CREATE, 0o644)
	if err != nil {
		return nil, nil, err
	}

	info, err := file.Stat()
	if err != nil {
		_ = file.Close()
		return nil, nil, err
	}

	capacity := config.Capacity
	if info.Size() > dataOffset {
		capacity = info.Size() - dataOffset
	}
	if capacity < minCapacity {
		_ = file.Close()
		return nil, nil, ErrCapacityTooSmall
	}

	fileSize := dataOffset + capacity
	if info.Size() < fileSize {
		if err := file.Truncate(fileSize); err != nil {
			_ = file.Close()
			return nil, nil, err
		}
	}

	report, best, err := loadRecovery(file, config.MaxPayload)
	if err != nil {
		_ = file.Close()
		return nil, nil, err
	}

	if best == nil {
		if len(report.Records) > 0 {
			best = &superblock{
				SlotSeq:  1,
				Cycle:    report.Cycle,
				NextSeq:  report.NextSeq,
				Capacity: uint64(report.Capacity),
			}
			if err := writeSuperblock(file, best, 0); err != nil {
				_ = file.Close()
				return nil, nil, err
			}
		} else {
			best = &superblock{
				SlotSeq:  1,
				Cycle:    1,
				NextSeq:  1,
				Capacity: uint64(capacity),
			}
			if err := writeSuperblock(file, best, 0); err != nil {
				_ = file.Close()
				return nil, nil, err
			}
			report = &Report{
				Capacity:      capacity,
				Cycle:         1,
				NextSeq:       1,
				WriteOffset:   0,
				TornOffset:    -1,
				SuperblockSeq: 1,
			}
		}
	} else if report.Cycle > best.Cycle {
		// The data chain is newer than the selected anchor, usually because
		// the newest anchor sector was damaged. Persist a repaired fence for
		// the chain actually selected from offset zero before appending.
		repaired := &superblock{
			SlotSeq:  best.SlotSeq + 1,
			Cycle:    report.Cycle,
			NextSeq:  report.NextSeq,
			Capacity: uint64(report.Capacity),
		}
		slot := int((repaired.SlotSeq - 1) % metaSlotCount)
		if err := writeSuperblock(file, repaired, slot); err != nil {
			_ = file.Close()
			return nil, nil, err
		}
		best = repaired
	}

	capacity = report.Capacity
	if capacity < minCapacity {
		_ = file.Close()
		return nil, nil, ErrCapacityTooSmall
	}
	if info.Size() < dataOffset+capacity {
		if err := file.Truncate(dataOffset + capacity); err != nil {
			_ = file.Close()
			return nil, nil, err
		}
	}

	writer := &WAL{
		config:   config,
		file:     file,
		cycle:    report.Cycle,
		nextSeq:  report.NextSeq,
		pos:      report.WriteOffset,
		capacity: capacity,
		sbSeq:    best.SlotSeq,
		report:   report,
	}
	return writer, report, nil
}

// Report returns the recovery report produced when the WAL was opened.
func (w *WAL) Report() *Report {
	w.mu.Lock()
	defer w.mu.Unlock()
	return w.report
}

// State returns a snapshot of the current writer position.
func (w *WAL) State() State {
	w.mu.Lock()
	defer w.mu.Unlock()
	return State{
		Cycle:       w.cycle,
		NextSeq:     w.nextSeq,
		WriteOffset: w.pos,
		Capacity:    w.capacity,
		Closed:      w.closed,
	}
}

// Append durably enqueues one framed record at the current ring frontier.
// It returns the monotonic sequence assigned to the record. Concurrent calls
// are serialized and preserve sequence/physical-order agreement.
func (w *WAL) Append(payload []byte) (uint64, error) {
	w.mu.Lock()
	defer w.mu.Unlock()

	if w.closed {
		return 0, ErrClosed
	}
	if len(payload) > w.config.MaxPayload {
		return 0, ErrPayloadTooLarge
	}

	length := frameLength(uint32(len(payload)))
	if length > w.capacity {
		return 0, ErrRecordTooLarge
	}

	if w.pos+length > w.capacity {
		newCycle := w.cycle + 1
		if err := w.writeCycleAnchorLocked(newCycle, w.nextSeq); err != nil {
			return 0, err
		}
		w.cycle = newCycle
		w.pos = 0
	}

	flags := byte(0)
	if w.pos == 0 {
		flags |= flagCycleStart
	}
	seq := w.nextSeq

	if cap(w.buf) < int(length) {
		w.buf = make([]byte, length)
	}
	w.buf = w.buf[:length]
	encodeFrame(w.buf, w.cycle, seq, flags, payload)

	absoluteOffset := dataOffset + w.pos
	n, err := w.file.WriteAt(w.buf, absoluteOffset)
	if err != nil {
		return 0, err
	}
	if int64(n) != length {
		return 0, io.ErrShortWrite
	}

	w.pos += length
	w.nextSeq = seq + 1

	if w.config.Durable {
		if err := w.file.Sync(); err != nil {
			return seq, err
		}
	}
	return seq, nil
}

// Sync flushes dirty file data and metadata to stable storage.
func (w *WAL) Sync() error {
	w.mu.Lock()
	defer w.mu.Unlock()
	if w.closed {
		return ErrClosed
	}
	return w.file.Sync()
}

// Close closes the underlying file. It is safe to call once; repeated calls
// return nil. Pending page-cache writes remain visible to a later Recover in
// the same filesystem; call Sync first when real power-loss durability is
// required.
func (w *WAL) Close() error {
	w.mu.Lock()
	defer w.mu.Unlock()
	if w.closed {
		return nil
	}
	w.closed = true
	return w.file.Close()
}

func (w *WAL) writeCycleAnchorLocked(cycle, nextSeq uint64) error {
	sb := &superblock{
		SlotSeq:  w.sbSeq + 1,
		Cycle:    cycle,
		NextSeq:  nextSeq,
		Capacity: uint64(w.capacity),
	}
	slot := int((sb.SlotSeq - 1) % metaSlotCount)
	if err := writeSuperblock(w.file, sb, slot); err != nil {
		return err
	}
	w.sbSeq = sb.SlotSeq
	if w.config.Durable || w.config.SyncOnWrap {
		if err := w.file.Sync(); err != nil {
			return err
		}
	}
	return nil
}

func writeSuperblock(file *os.File, sb *superblock, slot int) error {
	if slot < 0 || slot >= metaSlotCount {
		return errors.New("wal: invalid superblock slot")
	}
	raw := encodeSuperblock(sb)
	n, err := file.WriteAt(raw, int64(slot)*metaSlotSize)
	if err != nil {
		return err
	}
	if n != len(raw) {
		return io.ErrShortWrite
	}
	return nil
}
