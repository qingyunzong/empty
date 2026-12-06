package diskbuffer

import (
	"context"
	"errors"
	"fmt"
	"io"
	"os"
	"sort"
	"strings"
	"sync"
)

// BackpressureBehavior controls producer behavior when MaxSize is reached.
type BackpressureBehavior string

const (
	// Block blocks Append until acked segments are deleted and quota is free.
	Block BackpressureBehavior = "BLOCK"
	// DropNewest discards the incoming record and updates drop counters.
	DropNewest BackpressureBehavior = "DROP_NEWEST"
)

var (
	// ErrClosed is returned after the buffer has been closed.
	ErrClosed = errors.New("diskbuffer: buffer is closed")
	// ErrBufferFull is returned for a dropped record or a failed non-blocking write.
	ErrBufferFull = errors.New("diskbuffer: buffer max_size reached")
	// ErrRecordTooLarge means one encoded record cannot fit the configured limit.
	ErrRecordTooLarge = errors.New("diskbuffer: record is larger than max_size")
	// ErrInvalidAck means an ack batch is nil or contains no usable IDs.
	ErrInvalidAck = errors.New("diskbuffer: invalid acknowledgement batch")
)

// Config configures a segmented disk buffer.
type Config struct {
	// Dir is the directory containing data files and dual ledger pages.
	Dir string
	// MaxSize is the maximum total on-disk data bytes. Zero means unlimited.
	MaxSize int64
	// MaxSegmentBytes is the soft upper size of one data segment.
	MaxSegmentBytes int64
	// Behavior selects BLOCK or DROP_NEWEST at MaxSize.
	Behavior BackpressureBehavior
	// DefaultMaxBatchRecords is used when ReadBatch receives a non-positive limit.
	DefaultMaxBatchRecords int
	// DefaultMaxBatchBytes is used when ReadBatch receives a non-positive byte limit.
	DefaultMaxBatchBytes int
}

// DefaultConfig returns a production-oriented configuration rooted at dir.
func DefaultConfig(dir string) Config {
	return Config{
		Dir:                    dir,
		MaxSize:                1 << 30,
		MaxSegmentBytes:        16 << 20,
		Behavior:               Block,
		DefaultMaxBatchRecords: 256,
		DefaultMaxBatchBytes:   1 << 20,
	}
}

func normalizeConfig(cfg Config) (Config, error) {
	cfg.Dir = strings.TrimSpace(cfg.Dir)
	if cfg.Dir == "" {
		return cfg, errors.New("diskbuffer: Config.Dir is required")
	}
	if cfg.MaxSize < 0 {
		return cfg, errors.New("diskbuffer: MaxSize must be non-negative")
	}
	if cfg.MaxSegmentBytes < 0 {
		return cfg, errors.New("diskbuffer: MaxSegmentBytes must be non-negative")
	}
	if cfg.MaxSegmentBytes == 0 {
		cfg.MaxSegmentBytes = 16 << 20
	}
	switch strings.ToUpper(strings.TrimSpace(string(cfg.Behavior))) {
	case "", string(Block):
		cfg.Behavior = Block
	case string(DropNewest):
		cfg.Behavior = DropNewest
	default:
		return cfg, fmt.Errorf("diskbuffer: unknown behavior %q", cfg.Behavior)
	}
	if cfg.DefaultMaxBatchRecords <= 0 {
		cfg.DefaultMaxBatchRecords = 256
	}
	if cfg.DefaultMaxBatchBytes <= 0 {
		cfg.DefaultMaxBatchBytes = 1 << 20
	}
	return cfg, nil
}

// Record is one decoded event returned to a consumer.
type Record struct {
	FileID  uint64
	Offset  int64
	ID      uint64
	Payload []byte
}

// Batch is a contiguous read claim. IDs are the exact record IDs in Records;
// recovery may make them non-contiguous after skipping previously acked ranges.
type Batch struct {
	Records []Record
	IDs     []uint64
}

// Stats is a consistent snapshot of buffer state and counters.
type Stats struct {
	Directory               string
	Behavior                BackpressureBehavior
	MaxSize                 int64
	TotalBytes              int64
	SegmentCount            int
	NextRecordID            uint64
	NextFileID              uint64
	WriteFileID             uint64
	ReaderFileID            uint64
	ReaderRecordID          uint64
	AckedWatermark          uint64
	AckedSparseRanges       int
	InFlightRecords         uint64
	AcceptedRecords         uint64
	AcceptedPayloadBytes    int64
	DroppedRecords          uint64
	DroppedPayloadBytes     int64
	DroppedDiskBytes        int64
	RecoveredTruncatedBytes int64
	RecoveredCorruptFrames  uint64
	Closed                  bool
}

// Buffer is a bounded segmented disk queue with durable ack watermarking.
type Buffer struct {
	cfg    Config
	ledger *ledgerStore

	mu         sync.Mutex
	readCond   *sync.Cond
	writeCond  *sync.Cond
	state      *LedgerState
	tracker    *ackTracker
	segments   map[uint64]*segmentState
	totalBytes int64

	nextRecordID uint64
	nextFileID   uint64

	writeFile   *os.File
	writeID     uint64
	writeOffset int64

	readFile   *os.File
	readFileID uint64
	readOffset int64

	closed                  bool
	recoveredTruncatedBytes int64
	recoveredCorruptFrames  uint64
}

// Open recovers a buffer from dir. Existing segments are validated and repaired,
// ledger ack state is loaded, and all persisted-but-unacked records are made
// available for replay.
func Open(cfg Config) (*Buffer, error) {
	cfg, err := normalizeConfig(cfg)
	if err != nil {
		return nil, err
	}
	if err := os.MkdirAll(cfg.Dir, 0o755); err != nil {
		return nil, fmt.Errorf("create buffer directory: %w", err)
	}

	ledger := newLedgerStore(cfg.Dir)
	state, err := ledger.load()
	if err != nil {
		return nil, fmt.Errorf("load dual-page ledger: %w", err)
	}

	buffer := &Buffer{
		cfg:      cfg,
		ledger:   ledger,
		state:    state,
		segments: make(map[uint64]*segmentState),
	}
	buffer.readCond = sync.NewCond(&buffer.mu)
	buffer.writeCond = sync.NewCond(&buffer.mu)

	buffer.mu.Lock()
	defer buffer.mu.Unlock()

	entries, err := os.ReadDir(cfg.Dir)
	if err != nil {
		return nil, fmt.Errorf("read buffer directory: %w", err)
	}

	var fileIDs []uint64
	for _, entry := range entries {
		if entry.IsDir() {
			continue
		}
		fileID, ok := parseDataFileID(entry.Name())
		if !ok {
			continue
		}
		segment, err := recoverDataFile(dataFilePath(cfg.Dir, fileID), fileID)
		if err != nil {
			return nil, err
		}
		buffer.segments[fileID] = segment
		buffer.totalBytes += segment.Size
		buffer.recoveredTruncatedBytes += segment.TruncatedBytes
		buffer.recoveredCorruptFrames += segment.CorruptFrames
		fileIDs = append(fileIDs, fileID)
	}
	sort.Slice(fileIDs, func(i, j int) bool { return fileIDs[i] < fileIDs[j] })

	buffer.nextFileID = state.NextFileID
	if len(fileIDs) > 0 && fileIDs[len(fileIDs)-1]+1 > buffer.nextFileID {
		buffer.nextFileID = fileIDs[len(fileIDs)-1] + 1
	}

	buffer.nextRecordID = state.NextRecordID
	if buffer.nextRecordID == 0 {
		buffer.nextRecordID = 1
	}
	for _, segment := range buffer.segments {
		if nextID := segment.LastRecordID + 1; nextID > buffer.nextRecordID {
			buffer.nextRecordID = nextID
		}
	}

	buffer.tracker = newAckTracker(state.ReaderRecordID, state.AckedRanges)
	buffer.syncLedgerFieldsLocked()

	if _, err := buffer.reclaimAckedSegmentsLocked(); err != nil {
		return nil, err
	}

	if highestID, ok := buffer.highestSegmentIDLocked(); ok {
		segment := buffer.segments[highestID]
		buffer.state.WriteFileID = highestID
		if !segment.Sealed {
			file, err := os.OpenFile(segment.Path, os.O_RDWR|os.O_APPEND, 0o644)
			if err != nil {
				return nil, fmt.Errorf("reopen active data segment: %w", err)
			}
			buffer.writeFile = file
			buffer.writeID = highestID
			buffer.writeOffset = segment.Size
		}
	}

	if err := buffer.ensureReadCursorLocked(); err != nil {
		return nil, err
	}
	buffer.syncLedgerFieldsLocked()
	if err := buffer.persistLedgerLocked(); err != nil {
		return nil, fmt.Errorf("persist recovered ledger: %w", err)
	}
	return buffer, nil
}

// Append appends one event and returns its monotonic record ID. In BLOCK mode
// it waits for disk quota to be released. In DROP_NEWEST mode it returns
// ErrBufferFull after incrementing drop counters.
func (b *Buffer) Append(payload []byte) (uint64, error) {
	return b.AppendContext(context.Background(), payload)
}

// AppendContext is Append with cancellation support for blocked backpressure.
func (b *Buffer) AppendContext(ctx context.Context, payload []byte) (uint64, error) {
	if ctx == nil {
		ctx = context.Background()
	}
	if len(payload) > int(^uint32(0)) {
		return 0, fmt.Errorf("%w: payload too large", ErrRecordTooLarge)
	}

	b.mu.Lock()
	defer b.mu.Unlock()

	stopWakeup := context.AfterFunc(ctx, b.writeCond.Broadcast)
	defer stopWakeup()

	for {
		if b.closed {
			return 0, ErrClosed
		}
		if err := ctx.Err(); err != nil {
			return 0, err
		}

		recordID := b.nextRecordID
		frame := encodeRecordFrame(recordID, payload)
		_, neededBytes := b.projectedAppendLocked(len(frame))
		if b.cfg.MaxSize > 0 && int64(len(frame)) > b.cfg.MaxSize {
			b.countDroppedLocked(int64(len(payload)), int64(len(frame)))
			return 0, fmt.Errorf("%w: encoded record %d bytes exceeds max_size %d",
				ErrRecordTooLarge, len(frame), b.cfg.MaxSize)
		}
		if b.cfg.MaxSize <= 0 || b.totalBytes+neededBytes <= b.cfg.MaxSize {
			return b.writeAppendLocked(recordID, frame, payload)
		}

		if b.cfg.Behavior == DropNewest {
			b.countDroppedLocked(int64(len(payload)), neededBytes)
			return 0, fmt.Errorf("%w: discarded newest record, total=%d needed=%d max=%d",
				ErrBufferFull, b.totalBytes, neededBytes, b.cfg.MaxSize)
		}
		b.writeCond.Wait()
	}
}

func (b *Buffer) writeAppendLocked(recordID uint64, frame, payload []byte) (uint64, error) {
	rollover, _ := b.projectedAppendLocked(len(frame))
	if rollover {
		if err := b.rollSegmentLocked(); err != nil {
			return 0, fmt.Errorf("roll data segment: %w", err)
		}
	}
	if b.writeFile == nil {
		if err := b.createWriteSegmentLocked(); err != nil {
			return 0, err
		}
	}

	if err := writeFull(b.writeFile, frame); err != nil {
		return 0, fmt.Errorf("write record %d: %w", recordID, err)
	}
	if err := b.writeFile.Sync(); err != nil {
		return 0, fmt.Errorf("sync record %d: %w", recordID, err)
	}

	frameLength := int64(len(frame))
	b.writeOffset += frameLength
	b.totalBytes += frameLength

	segment := b.segments[b.writeID]
	if segment.FirstRecordID == 0 {
		segment.FirstRecordID = recordID
	}
	segment.LastRecordID = recordID
	segment.RecordCount++
	segment.Size = b.writeOffset

	b.nextRecordID++
	b.state.NextRecordID = b.nextRecordID
	b.state.AcceptedRecords++
	b.state.AcceptedPayloadBytes += int64(len(payload))

	b.readCond.Broadcast()
	return recordID, nil
}

func (b *Buffer) countDroppedLocked(payloadLength, diskBytes int64) {
	b.state.DroppedRecords++
	b.state.DroppedPayloadBytes += int64(payloadLength)
	b.state.DroppedDiskBytes += int64(diskBytes)
}

func (b *Buffer) projectedAppendLocked(frameLength int) (bool, int64) {
	rollover := b.writeFile != nil &&
		b.writeOffset > 0 &&
		b.writeOffset+int64(frameLength) > b.cfg.MaxSegmentBytes
	needed := int64(frameLength)
	if rollover {
		needed += TailFrameSize
	}
	return rollover, needed
}

func (b *Buffer) createWriteSegmentLocked() error {
	fileID := b.nextFileID
	path := dataFilePath(b.cfg.Dir, fileID)
	file, err := os.OpenFile(path, os.O_RDWR|os.O_CREATE|os.O_APPEND, 0o644)
	if err != nil {
		return fmt.Errorf("create data segment %s: %w", path, err)
	}
	if err := syncDirectory(b.cfg.Dir); err != nil {
		_ = file.Close()
		return err
	}

	b.nextFileID = fileID + 1
	b.writeFile = file
	b.writeID = fileID
	b.writeOffset = 0
	b.segments[fileID] = &segmentState{ID: fileID, Path: path, Size: 0}
	b.state.WriteFileID = fileID
	b.state.NextFileID = b.nextFileID
	if err := b.persistLedgerLocked(); err != nil {
		return fmt.Errorf("persist new segment ledger: %w", err)
	}
	return nil
}

func (b *Buffer) rollSegmentLocked() error {
	if b.writeFile == nil {
		return nil
	}
	segment := b.segments[b.writeID]
	lastID := uint64(0)
	count := uint64(0)
	if segment != nil {
		lastID = segment.LastRecordID
		count = segment.RecordCount
	}
	marker := encodeTailFrame(b.writeID, lastID, count, uint64(b.writeOffset))
	if err := writeFull(b.writeFile, marker); err != nil {
		return fmt.Errorf("write tail marker: %w", err)
	}
	if err := b.writeFile.Sync(); err != nil {
		return fmt.Errorf("sync tail marker: %w", err)
	}
	if err := b.writeFile.Close(); err != nil {
		return fmt.Errorf("close rolled segment: %w", err)
	}
	b.writeFile = nil

	markerLength := int64(len(marker))
	b.writeOffset += markerLength
	b.totalBytes += markerLength
	if segment != nil {
		segment.Size = b.writeOffset
		segment.Sealed = true
		segment.TailOffset = b.writeOffset - markerLength
	}
	if err := syncDirectory(b.cfg.Dir); err != nil {
		return err
	}
	return b.createWriteSegmentLocked()
}

// ReadBatch reads up to maxRecords records or approximately maxBytes payload
// bytes. It blocks until at least one currently replayable record is available
// or ctx is canceled. Returned records are claimed as read-unacked.
func (b *Buffer) ReadBatch(ctx context.Context, maxRecords, maxBytes int) (*Batch, error) {
	if ctx == nil {
		ctx = context.Background()
	}
	if maxRecords <= 0 {
		maxRecords = b.cfg.DefaultMaxBatchRecords
	}
	if maxBytes <= 0 {
		maxBytes = b.cfg.DefaultMaxBatchBytes
	}

	b.mu.Lock()
	defer b.mu.Unlock()

	stopWakeup := context.AfterFunc(ctx, b.readCond.Broadcast)
	defer stopWakeup()

	for {
		if b.closed {
			return nil, ErrClosed
		}
		if err := ctx.Err(); err != nil {
			return nil, err
		}
		batch, err := b.readBatchLocked(maxRecords, maxBytes)
		if err != nil {
			return nil, err
		}
		if len(batch.Records) > 0 {
			b.tracker.addClaimedIDs(batch.IDs)
			return batch, nil
		}
		b.readCond.Wait()
	}
}

func (b *Buffer) readBatchLocked(maxRecords, maxBytes int) (*Batch, error) {
	batch := &Batch{}
	var batchBytes int64
	for len(batch.Records) < maxRecords && batchBytes < int64(maxBytes) {
		record, err := b.readNextRecordLocked()
		if err != nil {
			return nil, err
		}
		if record == nil {
			break
		}
		batch.Records = append(batch.Records, *record)
		batch.IDs = append(batch.IDs, record.ID)
		batchBytes += RecordHeaderSize + int64(len(record.Payload))
	}
	return batch, nil
}

func (b *Buffer) ensureReadCursorLocked() error {
	if b.readFile != nil {
		return nil
	}
	for _, fileID := range b.sortedSegmentIDsLocked() {
		segment := b.segments[fileID]
		if segment.RecordCount == 0 || b.tracker.coversRange(segment.FirstRecordID, segment.LastRecordID) {
			continue
		}
		file, err := os.Open(segment.Path)
		if err != nil {
			return fmt.Errorf("open read segment %s: %w", segment.Path, err)
		}
		b.readFile = file
		b.readFileID = fileID
		b.readOffset = 0
		return nil
	}
	return nil
}

func (b *Buffer) advanceReadSegmentLocked() (bool, error) {
	currentID := b.readFileID
	nextID, found := uint64(0), false
	for fileID := range b.segments {
		if fileID <= currentID {
			continue
		}
		if !found || fileID < nextID {
			nextID = fileID
			found = true
		}
	}
	if !found {
		return false, nil
	}
	if b.readFile != nil {
		_ = b.readFile.Close()
		b.readFile = nil
	}
	segment := b.segments[nextID]
	file, err := os.Open(segment.Path)
	if err != nil {
		return false, fmt.Errorf("open next read segment %s: %w", segment.Path, err)
	}
	b.readFile = file
	b.readFileID = nextID
	b.readOffset = 0
	return true, nil
}

func (b *Buffer) readNextRecordLocked() (*Record, error) {
	for {
		if b.readFile == nil {
			if err := b.ensureReadCursorLocked(); err != nil {
				return nil, err
			}
			if b.readFile == nil {
				return nil, nil
			}
		}
		segment := b.segments[b.readFileID]
		if segment == nil {
			_ = b.readFile.Close()
			b.readFile = nil
			continue
		}

		var headerBuffer [RecordHeaderSize]byte
		headerCount, err := b.readFile.ReadAt(headerBuffer[:], b.readOffset)
		if err != nil && !errors.Is(err, io.EOF) {
			return nil, fmt.Errorf("read record header at %d: %w", b.readOffset, err)
		}
		if headerCount < RecordHeaderSize {
			if errors.Is(err, io.EOF) && headerCount == 0 {
				return nil, nil
			}
			return nil, fmt.Errorf("%w: short header at offset %d", ErrShortFrame, b.readOffset)
		}
		header, err := decodeFrameHeader(headerBuffer[:])
		if err != nil {
			return nil, err
		}

		frameEnd := b.readOffset + RecordHeaderSize + int64(header.PayloadLen)
		if frameEnd > segment.Size {
			return nil, fmt.Errorf("frame at offset %d exceeds segment size %d", b.readOffset, segment.Size)
		}
		payload := make([]byte, header.PayloadLen)
		payloadCount, err := b.readFile.ReadAt(payload, b.readOffset+RecordHeaderSize)
		if err != nil && !errors.Is(err, io.EOF) {
			return nil, fmt.Errorf("read record payload: %w", err)
		}
		if payloadCount != int(header.PayloadLen) {
			return nil, fmt.Errorf("%w: payload at offset %d", ErrShortFrame, b.readOffset)
		}
		if err := verifyPayloadCRC(payload, header.PayloadCRC); err != nil {
			return nil, err
		}

		recordOffset := b.readOffset
		b.readOffset = frameEnd
		if header.Magic == TailMagic {
			advanced, err := b.advanceReadSegmentLocked()
			if err != nil {
				return nil, err
			}
			if !advanced {
				return nil, nil
			}
			continue
		}
		if b.tracker.isAcked(header.RecordID) {
			continue
		}
		return &Record{
			FileID:  b.readFileID,
			Offset:  recordOffset,
			ID:      header.RecordID,
			Payload: payload,
		}, nil
	}
}

// Ack acknowledges every ID in a consumer batch. Acks may arrive out of order;
// the contiguous watermark and persisted sparse intervals are advanced only as
// holes are filled. Fully acknowledged sealed segments are unlinked immediately.
func (b *Buffer) Ack(batch *Batch) error {
	if batch == nil {
		return ErrInvalidAck
	}
	ids := batch.IDs
	if len(ids) == 0 {
		ids = make([]uint64, 0, len(batch.Records))
		for _, record := range batch.Records {
			ids = append(ids, record.ID)
		}
	}
	return b.AckIDs(ids...)
}

// AckIDs acknowledges an explicit set of record IDs, including sparse/out-of-order sets.
func (b *Buffer) AckIDs(ids ...uint64) error {
	b.mu.Lock()
	defer b.mu.Unlock()
	if b.closed {
		return ErrClosed
	}
	if len(ids) == 0 {
		return nil
	}

	b.tracker.ackIDs(ids)
	b.syncLedgerFieldsLocked()
	if err := b.persistLedgerLocked(); err != nil {
		return fmt.Errorf("persist acknowledgement ledger: %w", err)
	}

	deleted, err := b.reclaimAckedSegmentsLocked()
	if err != nil {
		return fmt.Errorf("reclaim acknowledged segments: %w", err)
	}
	if len(deleted) > 0 {
		b.writeCond.Broadcast()
	}
	return nil
}

func (b *Buffer) reclaimAckedSegmentsLocked() ([]uint64, error) {
	var deleted []uint64
	for _, fileID := range b.sortedSegmentIDsLocked() {
		segment := b.segments[fileID]
		if segment == nil || segment.RecordCount == 0 {
			continue
		}
		// The open write segment can still receive new records; its blocks are
		// not releasable until rollover or Close seals it.
		if b.writeFile != nil && b.writeID == fileID {
			continue
		}
		if !b.tracker.coversRange(segment.FirstRecordID, segment.LastRecordID) {
			continue
		}
		if b.readFile != nil && b.readFileID == fileID {
			_ = b.readFile.Close()
			b.readFile = nil
			b.readFileID = 0
			b.readOffset = 0
		}
		if err := os.Remove(segment.Path); err != nil && !errors.Is(err, os.ErrNotExist) {
			return deleted, fmt.Errorf("unlink segment %s: %w", segment.Path, err)
		}
		if err := syncDirectory(b.cfg.Dir); err != nil {
			return deleted, err
		}
		b.totalBytes -= segment.Size
		if b.totalBytes < 0 {
			b.totalBytes = 0
		}
		delete(b.segments, fileID)
		deleted = append(deleted, fileID)
	}
	return deleted, nil
}

func (b *Buffer) sortedSegmentIDsLocked() []uint64 {
	ids := make([]uint64, 0, len(b.segments))
	for fileID := range b.segments {
		ids = append(ids, fileID)
	}
	sort.Slice(ids, func(i, j int) bool { return ids[i] < ids[j] })
	return ids
}

func (b *Buffer) highestSegmentIDLocked() (uint64, bool) {
	ids := b.sortedSegmentIDsLocked()
	if len(ids) == 0 {
		return 0, false
	}
	return ids[len(ids)-1], true
}

func (b *Buffer) syncLedgerFieldsLocked() {
	b.state.ReaderRecordID = b.tracker.watermark
	b.state.AckedWatermark = b.tracker.watermark
	b.state.AckedRanges = b.tracker.ackedRanges()
	b.state.NextRecordID = b.nextRecordID
	b.state.NextFileID = b.nextFileID
	if b.writeFile != nil {
		b.state.WriteFileID = b.writeID
	}
	if b.tracker.watermark > 0 {
		for _, fileID := range b.sortedSegmentIDsLocked() {
			segment := b.segments[fileID]
			if segment.FirstRecordID <= b.tracker.watermark && b.tracker.watermark <= segment.LastRecordID {
				b.state.ReaderFileID = fileID
				break
			}
		}
	}
}

func (b *Buffer) persistLedgerLocked() error {
	b.syncLedgerFieldsLocked()
	return b.ledger.save(b.state)
}

// Stats returns a consistent snapshot.
func (b *Buffer) Stats() Stats {
	b.mu.Lock()
	defer b.mu.Unlock()
	return Stats{
		Directory:               b.cfg.Dir,
		Behavior:                b.cfg.Behavior,
		MaxSize:                 b.cfg.MaxSize,
		TotalBytes:              b.totalBytes,
		SegmentCount:            len(b.segments),
		NextRecordID:            b.nextRecordID,
		NextFileID:              b.nextFileID,
		WriteFileID:             b.writeID,
		ReaderFileID:            b.state.ReaderFileID,
		ReaderRecordID:          b.state.ReaderRecordID,
		AckedWatermark:          b.tracker.watermark,
		AckedSparseRanges:       len(b.tracker.acked),
		InFlightRecords:         b.tracker.claimedCount(),
		AcceptedRecords:         b.state.AcceptedRecords,
		AcceptedPayloadBytes:    b.state.AcceptedPayloadBytes,
		DroppedRecords:          b.state.DroppedRecords,
		DroppedPayloadBytes:     b.state.DroppedPayloadBytes,
		DroppedDiskBytes:        b.state.DroppedDiskBytes,
		RecoveredTruncatedBytes: b.recoveredTruncatedBytes,
		RecoveredCorruptFrames:  b.recoveredCorruptFrames,
		Closed:                  b.closed,
	}
}

// Close appends a clean tail marker to the active segment, reclaims fully acked
// segments, persists the final ledger, and releases file handles.
func (b *Buffer) Close() error {
	b.mu.Lock()
	defer b.mu.Unlock()
	if b.closed {
		return nil
	}
	b.closed = true

	var closeErrors []error
	if b.readFile != nil {
		if err := b.readFile.Close(); err != nil {
			closeErrors = append(closeErrors, fmt.Errorf("close read segment: %w", err))
		}
		b.readFile = nil
		b.readFileID = 0
		b.readOffset = 0
	}

	if b.writeFile != nil {
		segment := b.segments[b.writeID]
		lastID, count := uint64(0), uint64(0)
		if segment != nil {
			lastID = segment.LastRecordID
			count = segment.RecordCount
		}
		marker := encodeTailFrame(b.writeID, lastID, count, uint64(b.writeOffset))
		if err := writeFull(b.writeFile, marker); err != nil {
			closeErrors = append(closeErrors, fmt.Errorf("write close marker: %w", err))
		}
		if err := b.writeFile.Sync(); err != nil {
			closeErrors = append(closeErrors, fmt.Errorf("sync close marker: %w", err))
		}
		if err := b.writeFile.Close(); err != nil {
			closeErrors = append(closeErrors, fmt.Errorf("close write segment: %w", err))
		}
		b.writeFile = nil
		markerLength := int64(len(marker))
		b.writeOffset += markerLength
		b.totalBytes += markerLength
		if segment != nil {
			segment.Size = b.writeOffset
			segment.Sealed = true
			segment.TailOffset = b.writeOffset - markerLength
		}
	}

	b.readCond.Broadcast()
	b.writeCond.Broadcast()

	if _, err := b.reclaimAckedSegmentsLocked(); err != nil {
		closeErrors = append(closeErrors, err)
	}
	if err := b.persistLedgerLocked(); err != nil {
		closeErrors = append(closeErrors, fmt.Errorf("persist close ledger: %w", err))
	}
	return errors.Join(closeErrors...)
}
