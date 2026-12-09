package recovery

import (
	"context"
	"fmt"
	"io"
	"os"
	"sort"
)

type ChecksumFunc func(payload []byte) uint64

type Config struct {
	Path             string
	Hasher           ChecksumFunc
	DryRun           bool
	TruncateTornTail bool
	SyncBoundary     bool
}

func DefaultConfig(path string) Config {
	return Config{
		Path:             path,
		Hasher:           DefaultChecksum,
		TruncateTornTail: true,
		SyncBoundary:     true,
	}
}

type Mismatch struct {
	BatchID  uint64
	Seq      uint32
	Expected uint64
	Actual   uint64
	Reason   string
}

type BatchRepair struct {
	BatchID        uint64
	Records        int
	Entries        []CheckEntry
	Aggregate      uint64
	BoundaryOffset int64
}

type Result struct {
	Report          *ScanReport
	PostScan        *ScanReport
	TruncatedTo     int64
	VerifiedBatches int
	RepairedBatches []BatchRepair
	Mismatches      []Mismatch
	DryRun          bool
}

func Repair(ctx context.Context, config Config) (*Result, error) {
	if config.Path == "" {
		return nil, fmt.Errorf("%w: empty path", ErrInvalidRepairConfig)
	}
	if config.Hasher == nil {
		config.Hasher = DefaultChecksum
	}
	if ctx == nil {
		ctx = context.Background()
	}

	report, err := Scan(config.Path)
	if err != nil {
		return nil, err
	}
	result := &Result{Report: report, DryRun: config.DryRun}

	if report.Damaged {
		if config.DryRun {
			result.TruncatedTo = report.ValidOffset
		} else if config.TruncateTornTail {
			if err := TruncateTail(config.Path, report.ValidOffset); err != nil {
				return result, err
			}
			result.TruncatedTo = report.ValidOffset
		} else {
			return result, fmt.Errorf("%w: offset %d: %s", ErrUnsafeTail, report.DamageOffset, report.Reason)
		}
	}

	dataFile, err := os.Open(config.Path)
	if err != nil {
		return result, err
	}
	defer dataFile.Close()

	var halfBatches []*BatchState
	for _, batch := range report.Batches {
		if err := ctx.Err(); err != nil {
			return result, err
		}
		terminal := batch.Terminal()
		if terminal == nil {
			halfBatches = append(halfBatches, batch)
			continue
		}

		result.VerifiedBatches++
		mismatches := verifyBatch(ctx, dataFile, batch, terminal, config.Hasher)
		result.Mismatches = append(result.Mismatches, mismatches...)
	}
	if len(result.Mismatches) > 0 {
		return result, fmt.Errorf("%w: %d record(s)", ErrChecksumMismatch, len(result.Mismatches))
	}

	var writer *Writer
	if !config.DryRun && len(halfBatches) > 0 {
		writer, err = OpenWriter(config.Path)
		if err != nil {
			return result, err
		}
	}

	for _, batch := range halfBatches {
		if err := ctx.Err(); err != nil {
			if writer != nil {
				_ = writer.Close()
			}
			return result, err
		}

		records := append([]DataRecord(nil), batch.Data...)
		sort.Slice(records, func(i, j int) bool {
			if records[i].Seq != records[j].Seq {
				return records[i].Seq < records[j].Seq
			}
			return records[i].Offset < records[j].Offset
		})

		entries := make([]CheckEntry, 0, len(records))
		for _, record := range records {
			payload, err := readRecordPayload(ctx, dataFile, record)
			if err != nil {
				if writer != nil {
					_ = writer.Close()
				}
				return result, err
			}
			entries = append(entries, CheckEntry{
				Seq:      record.Seq,
				Checksum: config.Hasher(payload),
			})
		}

		aggregate := AggregateChecksum(entries)
		repair := BatchRepair{
			BatchID:   batch.ID,
			Records:   len(entries),
			Entries:   entries,
			Aggregate: aggregate,
		}

		if writer != nil {
			repair.BoundaryOffset, err = writer.AppendBoundary(batch.ID, entries, true)
			if err != nil {
				_ = writer.Close()
				return result, err
			}
		}
		result.RepairedBatches = append(result.RepairedBatches, repair)
	}

	if writer != nil {
		if config.SyncBoundary {
			if err := writer.Sync(); err != nil {
				_ = writer.Close()
				return result, err
			}
		}
		if err := writer.Close(); err != nil {
			return result, err
		}
	}

	if !config.DryRun {
		postScan, err := Scan(config.Path)
		if err != nil {
			return result, err
		}
		result.PostScan = postScan
		if err := verifyScan(ctx, postScan, config.Hasher); err != nil {
			return result, err
		}
	}

	return result, nil
}

func Verify(ctx context.Context, path string, hasher ChecksumFunc) (*ScanReport, error) {
	if hasher == nil {
		hasher = DefaultChecksum
	}
	report, err := Scan(path)
	if err != nil {
		return nil, err
	}
	if report.Damaged {
		return report, fmt.Errorf("%w: offset %d: %s", ErrUnsafeTail, report.DamageOffset, report.Reason)
	}

	file, err := os.Open(path)
	if err != nil {
		return report, err
	}
	defer file.Close()

	if err := verifyScan(ctx, report, hasher); err != nil {
		return report, err
	}
	return report, nil
}

func verifyScan(ctx context.Context, report *ScanReport, hasher ChecksumFunc) error {
	file, err := os.Open(report.Path)
	if err != nil {
		return err
	}
	defer file.Close()

	var mismatches []Mismatch
	for _, batch := range report.Batches {
		if err := ctx.Err(); err != nil {
			return err
		}
		terminal := batch.Terminal()
		if terminal == nil {
			mismatches = append(mismatches, Mismatch{
				BatchID: batch.ID,
				Reason:  "missing terminal check boundary",
			})
			continue
		}
		mismatches = append(mismatches, verifyBatch(ctx, file, batch, terminal, hasher)...)
	}
	if len(mismatches) > 0 {
		return fmt.Errorf("%w: %d record(s)", ErrChecksumMismatch, len(mismatches))
	}
	return nil
}

func verifyBatch(ctx context.Context, file *os.File, batch *BatchState, boundary *Boundary, hasher ChecksumFunc) []Mismatch {
	mismatches := make([]Mismatch, 0)
	entriesBySeq := make(map[uint32]CheckEntry, len(boundary.Entries))
	for _, entry := range boundary.Entries {
		entriesBySeq[entry.Seq] = entry
	}

	if len(boundary.Entries) != len(batch.Data) {
		mismatches = append(mismatches, Mismatch{
			BatchID: batch.ID,
			Reason:  fmt.Sprintf("boundary count %d does not match data records %d", boundary.Count, len(batch.Data)),
		})
	}

	for _, record := range batch.Data {
		if err := ctx.Err(); err != nil {
			mismatches = append(mismatches, Mismatch{BatchID: batch.ID, Seq: record.Seq, Reason: err.Error()})
			continue
		}
		payload, err := readRecordPayload(ctx, file, record)
		if err != nil {
			mismatches = append(mismatches, Mismatch{BatchID: batch.ID, Seq: record.Seq, Reason: err.Error()})
			continue
		}
		actual := hasher(payload)
		expected, ok := entriesBySeq[record.Seq]
		if !ok {
			mismatches = append(mismatches, Mismatch{BatchID: batch.ID, Seq: record.Seq, Actual: actual, Reason: "checksum entry missing"})
			continue
		}
		if expected.Checksum != actual {
			mismatches = append(mismatches, Mismatch{
				BatchID:  batch.ID,
				Seq:      record.Seq,
				Expected: expected.Checksum,
				Actual:   actual,
				Reason:   "payload checksum changed",
			})
		}
	}
	return mismatches
}

func readRecordPayload(ctx context.Context, file *os.File, record DataRecord) ([]byte, error) {
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	payload := make([]byte, record.Length)
	if record.Length == 0 {
		return payload, nil
	}
	section := io.NewSectionReader(file, record.PayloadOffset, int64(record.Length))
	if _, err := io.ReadFull(section, payload); err != nil {
		return nil, fmt.Errorf("read batch %d seq %d payload: %w", record.BatchID, record.Seq, err)
	}
	return payload, nil
}

var _ ChecksumFunc = DefaultChecksum
