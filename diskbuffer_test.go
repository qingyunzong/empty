package diskbuffer_test

import (
	"bytes"
	"context"
	"encoding/binary"
	"errors"
	"os"
	"path/filepath"
	"reflect"
	"sort"
	"strings"
	"testing"
	"time"

	diskbuffer "prescreen.local/ps-dc87c98bc9"
)

func testConfig(dir string) diskbuffer.Config {
	cfg := diskbuffer.DefaultConfig(dir)
	cfg.MaxSize = 64 << 20
	cfg.MaxSegmentBytes = 512
	cfg.Behavior = diskbuffer.Block
	return cfg
}

func listDataFiles(t *testing.T, dir string) []string {
	t.Helper()
	entries, err := os.ReadDir(dir)
	if err != nil {
		t.Fatalf("read directory %s: %v", dir, err)
	}
	var names []string
	for _, entry := range entries {
		if entry.IsDir() {
			continue
		}
		name := entry.Name()
		if strings.HasPrefix(name, diskbuffer.DataFilePrefix) && strings.HasSuffix(name, diskbuffer.DataFileSuffix) {
			names = append(names, name)
		}
	}
	sort.Strings(names)
	return names
}

func readBatchWithTimeout(t *testing.T, b *diskbuffer.Buffer, timeout time.Duration, maxRecords, maxBytes int) (*diskbuffer.Batch, error) {
	t.Helper()
	ctx, cancel := context.WithTimeout(context.Background(), timeout)
	defer cancel()
	return b.ReadBatch(ctx, maxRecords, maxBytes)
}

func collectAllIDs(t *testing.T, b *diskbuffer.Buffer, wait time.Duration) []uint64 {
	t.Helper()
	var ids []uint64
	for {
		batch, err := readBatchWithTimeout(t, b, wait, 64, 1<<20)
		if err != nil {
			if errors.Is(err, context.DeadlineExceeded) {
				return ids
			}
			t.Fatalf("ReadBatch during replay: %v", err)
		}
		ids = append(ids, batch.IDs...)
	}
}

func assertIDSequence(t *testing.T, got []uint64, wantStart, wantEnd uint64) {
	t.Helper()
	want := make([]uint64, 0, wantEnd-wantStart+1)
	for id := wantStart; id <= wantEnd; id++ {
		want = append(want, id)
	}
	if !reflect.DeepEqual(got, want) {
		t.Fatalf("record IDs mismatch:\nwant %v\ngot  %v", want, got)
	}
}

func appendRecords(t *testing.T, b *diskbuffer.Buffer, count int, payload []byte) {
	t.Helper()
	for expectedID := uint64(1); expectedID <= uint64(count); expectedID++ {
		id, err := b.Append(payload)
		if err != nil {
			t.Fatalf("Append record %d: %v", expectedID, err)
		}
		if id != expectedID {
			t.Fatalf("record ID = %d, want %d", id, expectedID)
		}
	}
}

func TestSegmentRolloverAndAutoDelete(t *testing.T) {
	dir := t.TempDir()
	cfg := testConfig(dir)
	cfg.MaxSegmentBytes = 288 // Four 72-byte frames per segment.

	b, err := diskbuffer.Open(cfg)
	if err != nil {
		t.Fatalf("Open: %v", err)
	}
	t.Cleanup(func() { _ = b.Close() })

	payload := bytes.Repeat([]byte("log-event-"), 4) // 40 payload bytes; 72 frame bytes.
	const recordCount = 40
	appendRecords(t, b, recordCount, payload)

	files := listDataFiles(t, dir)
	if len(files) != 10 {
		t.Fatalf("data file count after rollover = %d (%v), want 10", len(files), files)
	}
	if files[0] != "buffer-data-0.dat" || files[9] != "buffer-data-9.dat" {
		t.Fatalf("unexpected segment names: %v", files)
	}

	var got []uint64
	for batchNumber := 0; batchNumber < recordCount/4; batchNumber++ {
		batch, err := readBatchWithTimeout(t, b, 2*time.Second, 4, 1<<20)
		if err != nil {
			t.Fatalf("ReadBatch batch %d: %v", batchNumber, err)
		}
		if len(batch.IDs) != 4 {
			t.Fatalf("batch %d has %d IDs: %v", batchNumber, len(batch.IDs), batch.IDs)
		}
		got = append(got, batch.IDs...)
		if err := b.Ack(batch); err != nil {
			t.Fatalf("Ack batch %d: %v", batchNumber, err)
		}

		remaining := listDataFiles(t, dir)
		if batchNumber == 0 {
			if len(remaining) != 9 || remaining[0] != "buffer-data-1.dat" {
				t.Fatalf("first sealed segment was not unlinked: %v", remaining)
			}
		}
	}
	assertIDSequence(t, got, 1, recordCount)

	stats := b.Stats()
	if stats.AckedWatermark != recordCount {
		t.Fatalf("AckedWatermark = %d, want %d", stats.AckedWatermark, recordCount)
	}
	if files := listDataFiles(t, dir); len(files) != 1 || files[0] != "buffer-data-9.dat" {
		t.Fatalf("active final segment should remain until Close: %v", files)
	}

	if err := b.Close(); err != nil {
		t.Fatalf("Close: %v", err)
	}
	if files := listDataFiles(t, dir); len(files) != 0 {
		t.Fatalf("fully acked segments remain after Close: %v", files)
	}
	for _, page := range []string{"buffer-ledger-0.ledger", "buffer-ledger-1.ledger"} {
		if _, err := os.Stat(filepath.Join(dir, page)); err != nil {
			t.Fatalf("ledger page %s missing: %v", page, err)
		}
	}
}

func TestOutOfOrderAckWatermark(t *testing.T) {
	dir := t.TempDir()
	cfg := testConfig(dir)
	cfg.MaxSegmentBytes = 1 << 20

	b, err := diskbuffer.Open(cfg)
	if err != nil {
		t.Fatalf("Open: %v", err)
	}
	t.Cleanup(func() { _ = b.Close() })

	payload := bytes.Repeat([]byte("m"), 16)
	appendRecords(t, b, 12, payload)

	var batches []*diskbuffer.Batch
	for i := 0; i < 4; i++ {
		batch, err := readBatchWithTimeout(t, b, 2*time.Second, 3, 4096)
		if err != nil {
			t.Fatalf("ReadBatch %d: %v", i, err)
		}
		wantStart := uint64(i*3 + 1)
		assertIDSequence(t, batch.IDs, wantStart, wantStart+2)
		batches = append(batches, batch)
	}

	// Ack C=[7,9], D=[10,12], A=[1,3], then B=[4,6].
	ackOrder := []int{2, 3, 0, 1}
	wantWatermarks := []uint64{0, 0, 3, 12}
	for step, batchIndex := range ackOrder {
		if err := b.Ack(batches[batchIndex]); err != nil {
			t.Fatalf("Ack order step %d: %v", step, err)
		}
		if got := b.Stats().AckedWatermark; got != wantWatermarks[step] {
			t.Fatalf("watermark after step %d = %d, want %d", step, got, wantWatermarks[step])
		}
	}

	if err := b.Close(); err != nil {
		t.Fatalf("Close: %v", err)
	}
	if files := listDataFiles(t, dir); len(files) != 0 {
		t.Fatalf("all acked segment was not reclaimed: %v", files)
	}

	reopened, err := diskbuffer.Open(cfg)
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	t.Cleanup(func() { _ = reopened.Close() })
	if ids := collectAllIDs(t, reopened, 250*time.Millisecond); len(ids) != 0 {
		t.Fatalf("acked records were redelivered after restart: %v", ids)
	}
}

func TestOutOfOrderAckSparseSetSurvivesRestart(t *testing.T) {
	dir := t.TempDir()
	cfg := testConfig(dir)
	cfg.MaxSegmentBytes = 1 << 20

	b, err := diskbuffer.Open(cfg)
	if err != nil {
		t.Fatalf("Open: %v", err)
	}

	payload := bytes.Repeat([]byte("o"), 16)
	appendRecords(t, b, 12, payload)

	var batches []*diskbuffer.Batch
	for i := 0; i < 4; i++ {
		batch, err := readBatchWithTimeout(t, b, 2*time.Second, 3, 4096)
		if err != nil {
			t.Fatalf("ReadBatch %d: %v", i, err)
		}
		batches = append(batches, batch)
	}

	if err := b.Ack(batches[2]); err != nil { // IDs 7..9
		t.Fatalf("Ack C: %v", err)
	}
	if err := b.Ack(batches[3]); err != nil { // IDs 10..12
		t.Fatalf("Ack D: %v", err)
	}
	if got := b.Stats().AckedWatermark; got != 0 {
		t.Fatalf("contiguous watermark = %d, want 0", got)
	}
	if ranges := b.Stats().AckedSparseRanges; ranges != 1 {
		t.Fatalf("sparse merged ranges = %d, want 1", ranges)
	}
	if err := b.Close(); err != nil {
		t.Fatalf("Close: %v", err)
	}

	reopened, err := diskbuffer.Open(cfg)
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	t.Cleanup(func() { _ = reopened.Close() })

	got := collectAllIDs(t, reopened, 500*time.Millisecond)
	assertIDSequence(t, got, 1, 6)
	if got := reopened.Stats().AckedWatermark; got != 0 {
		t.Fatalf("recovered watermark = %d, want 0", got)
	}

	remaining := []uint64{1, 2, 3, 4, 5, 6}
	if err := reopened.AckIDs(remaining...); err != nil {
		t.Fatalf("Ack remaining IDs: %v", err)
	}
	if got := reopened.Stats().AckedWatermark; got != 12 {
		t.Fatalf("watermark after filling hole = %d, want 12", got)
	}
	if ranges := reopened.Stats().AckedSparseRanges; ranges != 0 {
		t.Fatalf("sparse ranges after contiguous advance = %d, want 0", ranges)
	}
	if files := listDataFiles(t, dir); len(files) != 0 {
		t.Fatalf("segment deleted after all IDs acked: %v", files)
	}
}

func TestBlockBackpressureReleasedBySegmentDeletion(t *testing.T) {
	dir := t.TempDir()
	cfg := diskbuffer.DefaultConfig(dir)
	cfg.MaxSize = 400
	cfg.MaxSegmentBytes = 96 // Two 48-byte frames plus 64-byte tail marker.
	cfg.Behavior = diskbuffer.Block

	b, err := diskbuffer.Open(cfg)
	if err != nil {
		t.Fatalf("Open: %v", err)
	}
	t.Cleanup(func() { _ = b.Close() })

	payload := bytes.Repeat([]byte("b"), 16)
	appendRecords(t, b, 5, payload)
	if got := b.Stats().TotalBytes; got != 368 {
		t.Fatalf("total bytes before blocked write = %d, want 368", got)
	}

	type appendResult struct {
		id  uint64
		err error
	}
	resultCh := make(chan appendResult, 1)
	go func() {
		id, err := b.Append(payload)
		resultCh <- appendResult{id: id, err: err}
	}()

	time.Sleep(200 * time.Millisecond)
	select {
	case result := <-resultCh:
		t.Fatalf("blocked Append completed before ack/reclaim: id=%d err=%v", result.id, result.err)
	case <-time.After(100 * time.Millisecond):
	}

	batch, err := readBatchWithTimeout(t, b, 2*time.Second, 10, 4096)
	if err != nil {
		t.Fatalf("ReadBatch: %v", err)
	}
	assertIDSequence(t, batch.IDs, 1, 5)
	if err := b.Ack(batch); err != nil {
		t.Fatalf("Ack batch: %v", err)
	}

	select {
	case result := <-resultCh:
		if result.err != nil {
			t.Fatalf("released Append failed: %v", result.err)
		}
		if result.id != 6 {
			t.Fatalf("released Append ID = %d, want 6", result.id)
		}
	case <-time.After(5 * time.Second):
		t.Fatal("BLOCK Append was not released after segment deletion")
	}

	nextBatch, err := readBatchWithTimeout(t, b, 2*time.Second, 10, 4096)
	if err != nil {
		t.Fatalf("ReadBatch after release: %v", err)
	}
	assertIDSequence(t, nextBatch.IDs, 6, 6)
	if stats := b.Stats(); stats.DroppedRecords != 0 {
		t.Fatalf("BLOCK mode dropped %d records", stats.DroppedRecords)
	}
}

func TestDropNewestCountsPrecisely(t *testing.T) {
	dir := t.TempDir()
	cfg := diskbuffer.DefaultConfig(dir)
	cfg.MaxSize = 128
	cfg.MaxSegmentBytes = 1 << 20
	cfg.Behavior = diskbuffer.DropNewest

	b, err := diskbuffer.Open(cfg)
	if err != nil {
		t.Fatalf("Open: %v", err)
	}
	t.Cleanup(func() { _ = b.Close() })

	payload := bytes.Repeat([]byte("d"), 16) // 48-byte frame.
	appendRecords(t, b, 2, payload)

	for dropped := uint64(1); dropped <= 2; dropped++ {
		id, err := b.Append(payload)
		if !errors.Is(err, diskbuffer.ErrBufferFull) {
			t.Fatalf("drop append %d error = %v, want ErrBufferFull", dropped, err)
		}
		if id != 0 {
			t.Fatalf("dropped append returned ID %d", id)
		}
	}

	stats := b.Stats()
	if stats.DroppedRecords != 2 {
		t.Fatalf("DroppedRecords = %d, want 2", stats.DroppedRecords)
	}
	if stats.DroppedPayloadBytes != 32 {
		t.Fatalf("DroppedPayloadBytes = %d, want 32", stats.DroppedPayloadBytes)
	}
	if stats.AcceptedRecords != 2 || stats.NextRecordID != 3 {
		t.Fatalf("accepted state = %d records, next ID %d", stats.AcceptedRecords, stats.NextRecordID)
	}
}

func TestCrashRecoveryTruncatedTailZeroLoss(t *testing.T) {
	dir := t.TempDir()
	cfg := testConfig(dir)
	cfg.MaxSegmentBytes = 512 // Nine 56-byte frames per segment.

	b, err := diskbuffer.Open(cfg)
	if err != nil {
		t.Fatalf("Open: %v", err)
	}
	payload := bytes.Repeat([]byte("r"), 24) // 32 header + 24 payload = 56 bytes.
	appendRecords(t, b, 30, payload)

	ackedPrefix := make([]uint64, 10)
	for i := range ackedPrefix {
		ackedPrefix[i] = uint64(i + 1)
	}
	if err := b.AckIDs(ackedPrefix...); err != nil {
		t.Fatalf("Ack prefix: %v", err)
	}
	if err := b.Close(); err != nil {
		t.Fatalf("Close before simulated crash: %v", err)
	}

	files := listDataFiles(t, dir)
	if len(files) != 3 {
		t.Fatalf("segments after prefix ack = %v, want 3", files)
	}
	activePath := filepath.Join(dir, files[len(files)-1])
	info, err := os.Stat(activePath)
	if err != nil {
		t.Fatalf("stat active segment: %v", err)
	}
	// Remove the clean tail marker and write a partial next record header.
	if err := os.Truncate(activePath, info.Size()-int64(diskbuffer.TailFrameSize)); err != nil {
		t.Fatalf("remove tail marker: %v", err)
	}
	partialHeader := make([]byte, 12)
	copy(partialHeader[0:4], diskbuffer.RecordMagic[:])
	binary.BigEndian.PutUint16(partialHeader[4:6], diskbuffer.RecordHeaderSize)
	crashFile, err := os.OpenFile(activePath, os.O_WRONLY|os.O_APPEND, 0o644)
	if err != nil {
		t.Fatalf("open simulated crash file: %v", err)
	}
	if _, err := crashFile.Write(partialHeader); err != nil {
		t.Fatalf("write partial record: %v", err)
	}
	if err := crashFile.Close(); err != nil {
		t.Fatalf("close simulated crash file: %v", err)
	}

	recovered, err := diskbuffer.Open(cfg)
	if err != nil {
		t.Fatalf("reopen after simulated crash: %v", err)
	}
	t.Cleanup(func() { _ = recovered.Close() })

	got := collectAllIDs(t, recovered, 500*time.Millisecond)
	assertIDSequence(t, got, 11, 30)
	stats := recovered.Stats()
	if stats.AckedWatermark != 10 {
		t.Fatalf("recovered watermark = %d, want 10", stats.AckedWatermark)
	}
	if stats.RecoveredTruncatedBytes < int64(len(partialHeader)) {
		t.Fatalf("truncated bytes = %d, want at least %d", stats.RecoveredTruncatedBytes, len(partialHeader))
	}
}

func TestCrashRecoveryCorruptTailCRC(t *testing.T) {
	dir := t.TempDir()
	cfg := testConfig(dir)
	cfg.MaxSegmentBytes = 1 << 20

	b, err := diskbuffer.Open(cfg)
	if err != nil {
		t.Fatalf("Open: %v", err)
	}
	payload := bytes.Repeat([]byte("c"), 24)
	appendRecords(t, b, 6, payload)
	if err := b.Close(); err != nil {
		t.Fatalf("Close: %v", err)
	}

	segmentPath := filepath.Join(dir, diskbuffer.DataFilePrefix+"0"+diskbuffer.DataFileSuffix)
	corruptFile, err := os.OpenFile(segmentPath, os.O_RDWR, 0o644)
	if err != nil {
		t.Fatalf("open segment for corruption: %v", err)
	}
	// Record 6 starts at 5*56; its payload begins at +32 and offset 320 is inside.
	var originalByte [1]byte
	if _, err := corruptFile.ReadAt(originalByte[:], 320); err != nil {
		t.Fatalf("read corruption target: %v", err)
	}
	if _, err := corruptFile.WriteAt([]byte{originalByte[0] ^ 0xff}, 320); err != nil {
		t.Fatalf("corrupt payload byte: %v", err)
	}
	if err := corruptFile.Sync(); err != nil {
		t.Fatalf("sync corruption: %v", err)
	}
	if err := corruptFile.Close(); err != nil {
		t.Fatalf("close corruption file: %v", err)
	}

	recovered, err := diskbuffer.Open(cfg)
	if err != nil {
		t.Fatalf("reopen after CRC corruption: %v", err)
	}
	t.Cleanup(func() { _ = recovered.Close() })

	got := collectAllIDs(t, recovered, 500*time.Millisecond)
	assertIDSequence(t, got, 1, 5)
	if stats := recovered.Stats(); stats.RecoveredCorruptFrames != 1 {
		t.Fatalf("RecoveredCorruptFrames = %d, want 1", stats.RecoveredCorruptFrames)
	}
}
