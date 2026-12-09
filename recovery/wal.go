package recovery

import (
	"errors"
	"fmt"
	"io"
	"os"
	"sort"
	"sync"
)

type DataRecord struct {
	Offset        int64
	PayloadOffset int64
	BatchID       uint64
	Seq           uint32
	Length        uint32
}

type Boundary struct {
	Offset    int64
	BatchID   uint64
	Count     int
	Aggregate uint64
	Repaired  bool
	Entries   []CheckEntry
}

type BatchState struct {
	ID         uint64
	Data       []DataRecord
	Boundaries []*Boundary
}

func (b *BatchState) Terminal() *Boundary {
	if len(b.Boundaries) == 0 {
		return nil
	}
	return b.Boundaries[len(b.Boundaries)-1]
}

func (b *BatchState) Complete() bool {
	return b.Terminal() != nil
}

type ScanReport struct {
	Path         string
	Size         int64
	ValidOffset  int64
	Damaged      bool
	DamageOffset int64
	Reason       string
	Batches      []*BatchState
	batchMap     map[uint64]*BatchState
}

func (r *ScanReport) Batch(id uint64) *BatchState {
	return r.batchMap[id]
}

func (r *ScanReport) HalfBatches() []*BatchState {
	var half []*BatchState
	for _, batch := range r.Batches {
		if !batch.Complete() {
			half = append(half, batch)
		}
	}
	return half
}

func Scan(path string) (*ScanReport, error) {
	file, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	defer file.Close()

	info, err := file.Stat()
	if err != nil {
		return nil, err
	}

	report := &ScanReport{
		Path:     path,
		Size:     info.Size(),
		batchMap: make(map[uint64]*BatchState),
	}

	offset := int64(0)
	for offset < report.Size {
		frameStart := offset
		headerBuffer := make([]byte, HeaderSize)
		readCount, readErr := file.ReadAt(headerBuffer, offset)
		if readErr != nil {
			if errors.Is(readErr, io.EOF) && readCount == 0 {
				break
			}
			report.markDamaged(frameStart, fmt.Sprintf("read header: %v", readErr))
			break
		}
		if readCount < HeaderSize {
			report.markDamaged(frameStart, "short frame header")
			break
		}

		frameHeader, err := decodeHeader(headerBuffer)
		if err != nil {
			report.markDamaged(frameStart, err.Error())
			break
		}
		if uint64(frameHeader.Length) > MaxPayload {
			report.markDamaged(frameStart, fmt.Sprintf("payload length %d exceeds limit", frameHeader.Length))
			break
		}

		payloadStart := frameStart + HeaderSize
		payloadEnd := payloadStart + int64(frameHeader.Length)
		if payloadEnd > report.Size {
			report.markDamaged(frameStart, fmt.Sprintf("truncated frame: want %d bytes at %d, file size %d", frameHeader.Length, payloadStart, report.Size))
			break
		}

		batch := report.batchFor(frameHeader.BatchID)
		switch frameHeader.Type {
		case FrameData:
			batch.Data = append(batch.Data, DataRecord{
				Offset:        frameStart,
				PayloadOffset: payloadStart,
				BatchID:       frameHeader.BatchID,
				Seq:           frameHeader.Seq,
				Length:        frameHeader.Length,
			})
		case FrameBoundary:
			payload := make([]byte, frameHeader.Length)
			if _, err := file.ReadAt(payload, payloadStart); err != nil {
				report.markDamaged(frameStart, fmt.Sprintf("read boundary payload: %v", err))
				break
			}
			entries, aggregate, err := DecodeEntries(payload)
			if err != nil {
				report.markDamaged(frameStart, err.Error())
				break
			}
			if frameHeader.Checksum != aggregate {
				report.markDamaged(frameStart, fmt.Sprintf("aggregate mismatch: header %#x payload %#x (%v)", frameHeader.Checksum, aggregate, ErrCorruptFrame))
				break
			}
			batch.Boundaries = append(batch.Boundaries, &Boundary{
				Offset:    frameStart,
				BatchID:   frameHeader.BatchID,
				Count:     len(entries),
				Aggregate: aggregate,
				Repaired:  frameHeader.Flags&FlagRepaired != 0,
				Entries:   entries,
			})
		default:
			report.markDamaged(frameStart, fmt.Sprintf("unknown frame type %d", frameHeader.Type))
			break
		}

		offset = payloadEnd
		report.ValidOffset = offset
	}

	report.Batches = make([]*BatchState, 0, len(report.batchMap))
	for _, batch := range report.batchMap {
		report.Batches = append(report.Batches, batch)
	}
	sort.Slice(report.Batches, func(i, j int) bool {
		return report.Batches[i].ID < report.Batches[j].ID
	})
	return report, nil
}

func (r *ScanReport) batchFor(id uint64) *BatchState {
	batch := r.batchMap[id]
	if batch == nil {
		batch = &BatchState{ID: id}
		r.batchMap[id] = batch
	}
	return batch
}

func (r *ScanReport) markDamaged(offset int64, reason string) {
	r.Damaged = true
	r.DamageOffset = offset
	r.ValidOffset = offset
	r.Reason = reason
}

func TruncateTail(path string, offset int64) error {
	file, err := os.OpenFile(path, os.O_RDWR, 0)
	if err != nil {
		return err
	}
	defer file.Close()
	if err := file.Truncate(offset); err != nil {
		return err
	}
	return file.Sync()
}

type Writer struct {
	mu     sync.Mutex
	file   *os.File
	offset int64
}

func OpenWriter(path string) (*Writer, error) {
	file, err := os.OpenFile(path, os.O_CREATE|os.O_RDWR|os.O_APPEND, 0o644)
	if err != nil {
		return nil, err
	}
	info, err := file.Stat()
	if err != nil {
		_ = file.Close()
		return nil, err
	}
	return &Writer{file: file, offset: info.Size()}, nil
}

func (w *Writer) Offset() int64 {
	w.mu.Lock()
	defer w.mu.Unlock()
	return w.offset
}

func (w *Writer) ReadPayloadAt(payloadOffset int64, length uint32) ([]byte, error) {
	w.mu.Lock()
	defer w.mu.Unlock()
	payload := make([]byte, length)
	if length == 0 {
		return payload, nil
	}
	if _, err := w.file.ReadAt(payload, payloadOffset); err != nil {
		return nil, err
	}
	return payload, nil
}

func (w *Writer) AppendData(batchID uint64, seq uint32, payload []byte) (int64, error) {
	if uint64(len(payload)) > MaxPayload {
		return 0, fmt.Errorf("%w: payload too large", ErrCorruptFrame)
	}

	w.mu.Lock()
	defer w.mu.Unlock()

	start := w.offset
	header := make([]byte, HeaderSize)
	writeHeader(header, FrameData, 0, batchID, seq, 0, uint32(len(payload)), 0)
	if err := w.writeAllLocked(header); err != nil {
		return start, err
	}
	if len(payload) > 0 {
		if err := w.writeAllLocked(payload); err != nil {
			return start, err
		}
	}
	w.offset += int64(HeaderSize + len(payload))
	return start, nil
}

func (w *Writer) AppendBoundary(batchID uint64, entries []CheckEntry, repaired bool) (int64, error) {
	payload, aggregate := EncodeEntries(entries)
	flags := uint8(0)
	if repaired {
		flags = FlagRepaired
	}

	w.mu.Lock()
	defer w.mu.Unlock()

	start := w.offset
	header := make([]byte, HeaderSize)
	writeHeader(header, FrameBoundary, flags, batchID, 0, uint32(len(entries)), uint32(len(payload)), aggregate)
	if err := w.writeAllLocked(header); err != nil {
		return start, err
	}
	if err := w.writeAllLocked(payload); err != nil {
		return start, err
	}
	w.offset += int64(HeaderSize + len(payload))
	return start, nil
}

func (w *Writer) Sync() error {
	w.mu.Lock()
	defer w.mu.Unlock()
	return w.file.Sync()
}

func (w *Writer) Close() error {
	w.mu.Lock()
	defer w.mu.Unlock()
	return w.file.Close()
}

func (w *Writer) writeAllLocked(buffer []byte) error {
	for len(buffer) > 0 {
		written, err := w.file.Write(buffer)
		if err != nil {
			return err
		}
		if written <= 0 {
			return io.ErrShortWrite
		}
		buffer = buffer[written:]
	}
	return nil
}
