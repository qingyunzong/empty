package recovery_test

import (
	"context"
	"encoding/binary"
	"errors"
	"hash/crc32"
	"os"
	"path/filepath"
	"sync"
	"sync/atomic"
	"testing"

	"prescreen.local/ps-da32f4c3eb/recovery"
)

func recoveryPayload(batchID uint64, seq uint32, size int) []byte {
	payload := make([]byte, size)
	for index := range payload {
		payload[index] = byte(batchID*131 + uint64(seq)*37 + uint64(index)*7 + uint64(index/16))
	}
	return payload
}

func TestRepairHalfBatches(t *testing.T) {
	path := filepath.Join(t.TempDir(), "wal.log")
	writer, err := recovery.OpenWriter(path)
	if err != nil {
		t.Fatal(err)
	}

	const halfBatchA = uint64(7)
	for seq := uint32(0); seq < 5; seq++ {
		payload := recoveryPayload(halfBatchA, seq, 1024+int(seq)*17)
		if _, err := writer.AppendData(halfBatchA, seq, payload); err != nil {
			t.Fatalf("append half batch A seq %d: %v", seq, err)
		}
	}

	const completeBatch = uint64(8)
	var completeEntries []recovery.CheckEntry
	for seq := uint32(0); seq < 4; seq++ {
		payload := recoveryPayload(completeBatch, seq, 2048+int(seq)*31)
		if _, err := writer.AppendData(completeBatch, seq, payload); err != nil {
			t.Fatalf("append complete batch seq %d: %v", seq, err)
		}
		completeEntries = append(completeEntries, recovery.CheckEntry{
			Seq:      seq,
			Checksum: recovery.DefaultChecksum(payload),
		})
	}
	if _, err := writer.AppendBoundary(completeBatch, completeEntries, false); err != nil {
		t.Fatal(err)
	}

	const halfBatchB = uint64(9)
	for seq := uint32(0); seq < 2; seq++ {
		payload := recoveryPayload(halfBatchB, seq, 256+int(seq)*64)
		if _, err := writer.AppendData(halfBatchB, seq, payload); err != nil {
			t.Fatalf("append half batch B seq %d: %v", seq, err)
		}
	}
	if err := writer.Close(); err != nil {
		t.Fatal(err)
	}

	beforeRepair, err := os.Stat(path)
	if err != nil {
		t.Fatal(err)
	}
	dryRun := recovery.DefaultConfig(path)
	dryRun.DryRun = true
	plan, err := recovery.Repair(context.Background(), dryRun)
	if err != nil {
		t.Fatalf("dry run repair: %v", err)
	}
	if len(plan.RepairedBatches) != 2 {
		t.Fatalf("dry run repairs = %d, want 2", len(plan.RepairedBatches))
	}
	afterDryRun, err := os.Stat(path)
	if err != nil {
		t.Fatal(err)
	}
	if afterDryRun.Size() != beforeRepair.Size() {
		t.Fatalf("dry run changed file size: %d -> %d", beforeRepair.Size(), afterDryRun.Size())
	}

	result, err := recovery.Repair(context.Background(), recovery.DefaultConfig(path))
	if err != nil {
		t.Fatalf("repair: %v", err)
	}
	if len(result.RepairedBatches) != 2 {
		t.Fatalf("repaired batches = %d, want 2", len(result.RepairedBatches))
	}

	repairedByID := make(map[uint64]recovery.BatchRepair)
	for _, repaired := range result.RepairedBatches {
		repairedByID[repaired.BatchID] = repaired
	}
	for batchID, recordCount := range map[uint64]int{halfBatchA: 5, halfBatchB: 2} {
		repaired, ok := repairedByID[batchID]
		if !ok {
			t.Fatalf("batch %d not repaired", batchID)
		}
		if repaired.Records != recordCount || len(repaired.Entries) != recordCount {
			t.Fatalf("batch %d records = %d/%d", batchID, repaired.Records, len(repaired.Entries))
		}
		for _, entry := range repaired.Entries {
			size := 1024 + int(entry.Seq)*17
			if batchID == halfBatchB {
				size = 256 + int(entry.Seq)*64
			}
			want := recovery.DefaultChecksum(recoveryPayload(batchID, entry.Seq, size))
			if entry.Checksum != want {
				t.Fatalf("repaired checksum batch %d seq %d = %#x, want %#x", batchID, entry.Seq, entry.Checksum, want)
			}
		}
	}

	report, err := recovery.Verify(context.Background(), path, nil)
	if err != nil {
		t.Fatalf("verify repaired WAL: %v", err)
	}
	if len(report.HalfBatches()) != 0 {
		t.Fatalf("half batches remain: %d", len(report.HalfBatches()))
	}
	for _, batch := range report.Batches {
		terminal := batch.Terminal()
		if terminal == nil {
			t.Fatalf("batch %d has no boundary", batch.ID)
		}
		if batch.ID == halfBatchA || batch.ID == halfBatchB {
			if !terminal.Repaired {
				t.Fatalf("repaired batch %d boundary flag not set", batch.ID)
			}
		}
	}
}

func TestRepairTornTail(t *testing.T) {
	path := filepath.Join(t.TempDir(), "wal-torn.log")
	writer, err := recovery.OpenWriter(path)
	if err != nil {
		t.Fatal(err)
	}
	const batchID = uint64(1)
	for seq := uint32(0); seq < 3; seq++ {
		payload := recoveryPayload(batchID, seq, 512)
		if _, err := writer.AppendData(batchID, seq, payload); err != nil {
			t.Fatal(err)
		}
	}
	if err := writer.Close(); err != nil {
		t.Fatal(err)
	}
	validInfo, err := os.Stat(path)
	if err != nil {
		t.Fatal(err)
	}
	validSize := validInfo.Size()

	torn, err := os.OpenFile(path, os.O_WRONLY|os.O_APPEND, 0o644)
	if err != nil {
		t.Fatal(err)
	}
	header := make([]byte, recovery.HeaderSize)
	copy(header[0:4], recovery.Magic)
	binary.LittleEndian.PutUint16(header[4:6], recovery.Version)
	header[6] = byte(recovery.FrameData)
	binary.LittleEndian.PutUint64(header[8:16], batchID)
	binary.LittleEndian.PutUint32(header[16:20], 3)
	binary.LittleEndian.PutUint32(header[24:28], 4096)
	binary.LittleEndian.PutUint32(header[36:recovery.HeaderSize], crc32.ChecksumIEEE(header[:36]))
	if _, err := torn.Write(header); err != nil {
		t.Fatal(err)
	}
	if _, err := torn.Write(make([]byte, 128)); err != nil {
		t.Fatal(err)
	}
	if err := torn.Close(); err != nil {
		t.Fatal(err)
	}

	scan, err := recovery.Scan(path)
	if err != nil {
		t.Fatal(err)
	}
	if !scan.Damaged || scan.DamageOffset != validSize {
		t.Fatalf("scan damaged=%v offset=%d valid=%d reason=%s", scan.Damaged, scan.DamageOffset, validSize, scan.Reason)
	}

	result, err := recovery.Repair(context.Background(), recovery.DefaultConfig(path))
	if err != nil {
		t.Fatalf("repair torn tail: %v", err)
	}
	if result.TruncatedTo != validSize {
		t.Fatalf("truncate offset = %d, want %d", result.TruncatedTo, validSize)
	}
	if len(result.RepairedBatches) != 1 || result.RepairedBatches[0].Records != 3 {
		t.Fatalf("unexpected repairs: %+v", result.RepairedBatches)
	}

	report, err := recovery.Verify(context.Background(), path, nil)
	if err != nil {
		t.Fatalf("verify after torn repair: %v", err)
	}
	if report.Damaged || len(report.HalfBatches()) != 0 {
		t.Fatalf("WAL not consistent: damaged=%v half=%d", report.Damaged, len(report.HalfBatches()))
	}
}

func TestRepairDetectsPayloadCorruption(t *testing.T) {
	path := filepath.Join(t.TempDir(), "wal-corrupt.log")
	writer, err := recovery.OpenWriter(path)
	if err != nil {
		t.Fatal(err)
	}
	const batchID = uint64(2)
	payload := recoveryPayload(batchID, 0, 4096)
	recordOffset, err := writer.AppendData(batchID, 0, payload)
	if err != nil {
		t.Fatal(err)
	}
	entries := []recovery.CheckEntry{{Seq: 0, Checksum: recovery.DefaultChecksum(payload)}}
	if _, err := writer.AppendBoundary(batchID, entries, false); err != nil {
		t.Fatal(err)
	}
	if err := writer.Close(); err != nil {
		t.Fatal(err)
	}

	scan, err := recovery.Scan(path)
	if err != nil {
		t.Fatal(err)
	}
	record := scan.Batches[0].Data[0]
	if record.Offset != recordOffset {
		t.Fatalf("record offset = %d, want %d", record.Offset, recordOffset)
	}

	mutate, err := os.OpenFile(path, os.O_RDWR, 0)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := mutate.WriteAt([]byte{0xff}, record.PayloadOffset); err != nil {
		t.Fatal(err)
	}
	if err := mutate.Close(); err != nil {
		t.Fatal(err)
	}

	_, err = recovery.Repair(context.Background(), recovery.DefaultConfig(path))
	if !errors.Is(err, recovery.ErrChecksumMismatch) {
		t.Fatalf("repair error = %v, want ErrChecksumMismatch", err)
	}
	if _, err := recovery.Verify(context.Background(), path, nil); !errors.Is(err, recovery.ErrChecksumMismatch) {
		t.Fatalf("verify error = %v, want ErrChecksumMismatch", err)
	}
}

func TestWriterConcurrentAppendAndRepair(t *testing.T) {
	path := filepath.Join(t.TempDir(), "wal-concurrent.log")
	writer, err := recovery.OpenWriter(path)
	if err != nil {
		t.Fatal(err)
	}

	const writers = 8
	const perWriter = 100
	const total = writers * perWriter
	var nextSeq atomic.Uint32
	var wg sync.WaitGroup
	for writerIndex := 0; writerIndex < writers; writerIndex++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for index := 0; index < perWriter; index++ {
				seq := nextSeq.Add(1) - 1
				payload := recoveryPayload(1, seq, 128)
				if _, err := writer.AppendData(1, seq, payload); err != nil {
					t.Errorf("append seq %d: %v", seq, err)
					return
				}
			}
		}()
	}
	wg.Wait()
	if err := writer.Close(); err != nil {
		t.Fatal(err)
	}

	result, err := recovery.Repair(context.Background(), recovery.DefaultConfig(path))
	if err != nil {
		t.Fatalf("repair concurrent WAL: %v", err)
	}
	if len(result.RepairedBatches) != 1 || result.RepairedBatches[0].Records != total {
		t.Fatalf("repaired records = %+v, want %d", result.RepairedBatches, total)
	}
	if _, err := recovery.Verify(context.Background(), path, nil); err != nil {
		t.Fatalf("verify concurrent WAL: %v", err)
	}
}
