package wal_test

import (
	"bytes"
	"fmt"
	"math/rand"
	"os"
	"path/filepath"
	"sync"
	"testing"
	"time"

	"prescreen.local/ps-6f7bc61f68"
)

func openTestWAL(t *testing.T, path string, capacity int64, maxPayload int) *wal.WAL {
	t.Helper()
	writer, report, err := wal.OpenWithReport(wal.Config{
		Path:       path,
		Capacity:   capacity,
		MaxPayload: maxPayload,
	})
	if err != nil {
		t.Fatalf("OpenWithReport: %v", err)
	}
	if report == nil {
		t.Fatal("OpenWithReport returned nil report")
	}
	return writer
}

func assertChain(t *testing.T, report *wal.Report) {
	t.Helper()
	if report == nil {
		t.Fatal("nil report")
	}
	var offset int64
	var expectedSeq uint64
	for index, record := range report.Records {
		if record.Offset != offset {
			t.Fatalf("record %d offset=%d, want %d", index, record.Offset, offset)
		}
		if index == 0 {
			expectedSeq = record.Seq
		} else {
			if record.Seq != expectedSeq+1 {
				t.Fatalf("sequence gap at record %d: %d after %d", index, record.Seq, expectedSeq)
			}
			if record.Cycle != report.Records[index-1].Cycle {
				t.Fatalf("cycle changed inside recovered chain at %d", index)
			}
		}
		expectedSeq = record.Seq
		offset += int64(32 + len(record.Payload) + 4)
	}
	if report.WriteOffset != offset {
		t.Fatalf("WriteOffset=%d, want end=%d", report.WriteOffset, offset)
	}
	if len(report.Records) > 0 {
		last := report.Records[len(report.Records)-1]
		if report.Cycle != last.Cycle {
			t.Fatalf("report cycle=%d but last record cycle=%d", report.Cycle, last.Cycle)
		}
		if report.NextSeq != last.Seq+1 {
			t.Fatalf("NextSeq=%d, want %d", report.NextSeq, last.Seq+1)
		}
	}
}

func TestCircularGenerationFence(t *testing.T) {
	path := filepath.Join(t.TempDir(), "generation.wal")
	writer := openTestWAL(t, path, 256, 64)

	for seq := uint64(1); seq <= 12; seq++ {
		payload := []byte(fmt.Sprintf("%08d", seq))
		got, err := writer.Append(payload)
		if err != nil {
			t.Fatalf("Append(%d): %v", seq, err)
		}
		if got != seq {
			t.Fatalf("Append seq=%d, want %d", got, seq)
		}
	}
	state := writer.State()
	if state.Cycle != 3 || state.NextSeq != 13 || state.WriteOffset != 88 {
		t.Fatalf("unexpected state before close: %+v", state)
	}
	if err := writer.Close(); err != nil {
		t.Fatalf("Close: %v", err)
	}

	report, err := wal.Recover(path)
	if err != nil {
		t.Fatalf("Recover: %v", err)
	}
	assertChain(t, report)

	wantSequences := []uint64{11, 12}
	if len(report.Records) != len(wantSequences) {
		t.Fatalf("recovered %d records, want %d (report=%+v)", len(report.Records), len(wantSequences), report)
	}
	for index, wantSeq := range wantSequences {
		record := report.Records[index]
		if record.Seq != wantSeq || record.Cycle != 3 {
			t.Fatalf("record %d has seq=%d cycle=%d, want seq=%d cycle=3", index, record.Seq, record.Cycle, wantSeq)
		}
		wantPayload := []byte(fmt.Sprintf("%08d", wantSeq))
		if !bytes.Equal(record.Payload, wantPayload) {
			t.Fatalf("payload=%q, want %q", record.Payload, wantPayload)
		}
	}
	if report.TornOffset != 88 {
		t.Fatalf("TornOffset=%d, want 88 (old cycle-2 residue starts there)", report.TornOffset)
	}

	writer = openTestWAL(t, path, 256, 64)
	state = writer.State()
	if state.Cycle != 3 || state.NextSeq != 13 || state.WriteOffset != 88 {
		t.Fatalf("reopened state=%+v, want cycle=3 next=13 offset=88", state)
	}
	for seq := uint64(13); seq <= 16; seq++ {
		if _, err := writer.Append([]byte(fmt.Sprintf("%08d", seq))); err != nil {
			t.Fatalf("reopen Append(%d): %v", seq, err)
		}
	}
	if err := writer.Close(); err != nil {
		t.Fatalf("reopen Close: %v", err)
	}

	report, err = wal.Recover(path)
	if err != nil {
		t.Fatalf("second Recover: %v", err)
	}
	assertChain(t, report)
	if len(report.Records) != 1 || report.Records[0].Seq != 16 || report.Cycle != 4 {
		t.Fatalf("after second wrap report=%+v records=%+v", report, report.Records)
	}
	if report.TornOffset != 44 {
		t.Fatalf("TornOffset=%d, want 44 (cycle-3 residue)", report.TornOffset)
	}
}

func TestTornTailAndCorruptFramesStopChain(t *testing.T) {
	path := filepath.Join(t.TempDir(), "torn.wal")
	writer := openTestWAL(t, path, 4096, 256)
	const recordPayload = 64
	for seq := 1; seq <= 20; seq++ {
		payload := bytes.Repeat([]byte{byte(seq)}, recordPayload)
		if _, err := writer.Append(payload); err != nil {
			t.Fatalf("Append %d: %v", seq, err)
		}
	}
	if err := writer.Close(); err != nil {
		t.Fatal(err)
	}

	clean, err := wal.Recover(path)
	if err != nil || len(clean.Records) != 20 {
		t.Fatalf("clean recover records=%d err=%v", len(clean.Records), err)
	}

	corruptPath := filepath.Join(t.TempDir(), "crc.wal")
	if err := copyFile(path, corruptPath); err != nil {
		t.Fatal(err)
	}
	file, err := os.OpenFile(corruptPath, os.O_RDWR, 0)
	if err != nil {
		t.Fatal(err)
	}
	lastPayloadOffset := wal.DataOffset() + 19*(32+recordPayload+4) + 32
	if _, err := file.WriteAt([]byte{0xff}, lastPayloadOffset); err != nil {
		t.Fatal(err)
	}
	if err := file.Close(); err != nil {
		t.Fatal(err)
	}
	report, err := wal.Recover(corruptPath)
	if err != nil {
		t.Fatalf("corrupt CRC recovery error: %v", err)
	}
	assertChain(t, report)
	if len(report.Records) != 19 || report.TornOffset != 19*(32+recordPayload+4) {
		t.Fatalf("CRC corruption report records=%d torn=%d", len(report.Records), report.TornOffset)
	}

	truncatedPath := filepath.Join(t.TempDir(), "trunc.wal")
	if err := copyFile(path, truncatedPath); err != nil {
		t.Fatal(err)
	}
	if err := os.Truncate(truncatedPath, wal.DataOffset()+19*(32+recordPayload+4)+10); err != nil {
		t.Fatal(err)
	}
	report, err = wal.Recover(truncatedPath)
	if err != nil {
		t.Fatalf("truncated recovery error: %v", err)
	}
	assertChain(t, report)
	if len(report.Records) != 19 || report.TornOffset != 19*(32+recordPayload+4) {
		t.Fatalf("truncation report records=%d torn=%d", len(report.Records), report.TornOffset)
	}
}

func TestSuperblockDamageDoesNotRollGeneration(t *testing.T) {
	for _, tc := range []struct {
		name    string
		offsets []int64
	}{
		{name: "newest-anchor-torn", offsets: []int64{0}},
		{name: "both-anchors-torn", offsets: []int64{0, 512}},
	} {
		t.Run(tc.name, func(t *testing.T) {
			path := filepath.Join(t.TempDir(), "sb-damage.wal")
			writer := openTestWAL(t, path, 256, 64)
			for seq := uint64(1); seq <= 12; seq++ {
				if _, err := writer.Append([]byte(fmt.Sprintf("%08d", seq))); err != nil {
					t.Fatal(err)
				}
			}
			if err := writer.Close(); err != nil {
				t.Fatal(err)
			}

			damage, err := os.OpenFile(path, os.O_RDWR, 0)
			if err != nil {
				t.Fatal(err)
			}
			for _, offset := range tc.offsets {
				if _, err := damage.WriteAt(make([]byte, 64), offset); err != nil {
					_ = damage.Close()
					t.Fatal(err)
				}
			}
			if err := damage.Close(); err != nil {
				t.Fatal(err)
			}

			report, err := wal.Recover(path)
			if err != nil {
				t.Fatalf("Recover after anchor damage: %v", err)
			}
			assertChain(t, report)
			if len(report.Records) != 2 || report.Cycle != 3 || report.Records[0].Seq != 11 || report.Records[1].Seq != 12 {
				t.Fatalf("unexpected damaged-anchor report: cycle=%d records=%+v", report.Cycle, report.Records)
			}

			writer, report, err = wal.OpenWithReport(wal.Config{Path: path, Capacity: 256, MaxPayload: 64})
			if err != nil {
				t.Fatalf("Open after anchor damage: %v", err)
			}
			if state := writer.State(); state.Cycle != 3 || state.NextSeq != 13 || state.WriteOffset != 88 {
				t.Fatalf("repaired state=%+v", state)
			}
			for seq := uint64(13); seq <= 16; seq++ {
				if _, err := writer.Append([]byte(fmt.Sprintf("%08d", seq))); err != nil {
					t.Fatalf("continue append %d: %v", seq, err)
				}
			}
			if err := writer.Close(); err != nil {
				t.Fatal(err)
			}

			final, err := wal.Recover(path)
			if err != nil {
				t.Fatal(err)
			}
			assertChain(t, final)
			if len(final.Records) != 1 || final.Records[0].Seq != 16 || final.Cycle != 4 {
				t.Fatalf("final report after repair=%+v", final)
			}
		})
	}
}

func TestRandomPowerLossCycles(t *testing.T) {
	for seed := int64(1); seed <= 24; seed++ {
		t.Run(fmt.Sprintf("seed-%02d", seed), func(t *testing.T) {
			rng := rand.New(rand.NewSource(seed * 1009))
			path := filepath.Join(t.TempDir(), "random-power.wal")
			writer, report, err := wal.OpenWithReport(wal.Config{
				Path:       path,
				Capacity:   4096,
				MaxPayload: 512,
			})
			if err != nil {
				t.Fatal(err)
			}
			expectedSeq := report.NextSeq

			for batch := 0; batch < 8; batch++ {
				count := 80 + rng.Intn(320)
				for i := 0; i < count; i++ {
					size := 1 + rng.Intn(160)
					payload := make([]byte, size)
					if _, err := rng.Read(payload); err != nil {
						t.Fatal(err)
					}
					seq, err := writer.Append(payload)
					if err != nil {
						t.Fatalf("seed %d batch %d append %d: %v", seed, batch, i, err)
					}
					if seq != expectedSeq {
						t.Fatalf("seed %d batch %d append %d seq=%d, want %d", seed, batch, i, seq, expectedSeq)
					}
					expectedSeq++
				}

				if err := writer.Close(); err != nil {
					t.Fatal(err)
				}
				if rng.Intn(2) == 0 {
					injectRandomDataDamage(t, path, rng)
				}

				report, err := wal.Recover(path)
				if err != nil {
					t.Fatalf("seed %d recover: %v", seed, err)
				}
				assertChain(t, report)

				writer, report, err = wal.OpenWithReport(wal.Config{
					Path:       path,
					Capacity:   4096,
					MaxPayload: 512,
				})
				if err != nil {
					t.Fatalf("seed %d reopen: %v", seed, err)
				}
				expectedSeq = report.NextSeq
			}
			if err := writer.Close(); err != nil {
				t.Fatal(err)
			}
		})
	}
}

func TestConcurrentAppendRace(t *testing.T) {
	path := filepath.Join(t.TempDir(), "concurrent.wal")
	writer := openTestWAL(t, path, 8192, 256)

	const workers = 8
	const perWorker = 2000
	var wg sync.WaitGroup
	errCh := make(chan error, workers)

	for worker := 0; worker < workers; worker++ {
		wg.Add(1)
		go func(workerID int) {
			defer wg.Done()
			rng := rand.New(rand.NewSource(int64(workerID + 1)))
			payload := make([]byte, 32)
			for i := 0; i < perWorker; i++ {
				if _, err := rng.Read(payload); err != nil {
					errCh <- err
					return
				}
				if _, err := writer.Append(payload); err != nil {
					errCh <- err
					return
				}
				if i%97 == 0 {
					if err := writer.Sync(); err != nil {
						errCh <- err
						return
					}
				}
			}
		}(worker)
	}

	wg.Wait()
	close(errCh)
	for err := range errCh {
		if err != nil {
			t.Fatalf("concurrent append: %v", err)
		}
	}
	if err := writer.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}

	report, err := wal.Recover(path)
	if err != nil {
		t.Fatalf("recover concurrent: %v", err)
	}
	assertChain(t, report)
	if len(report.Records) == 0 {
		t.Fatal("concurrent recovery returned no records")
	}

	seen := make(map[uint64]struct{}, len(report.Records))
	for _, record := range report.Records {
		if _, duplicate := seen[record.Seq]; duplicate {
			t.Fatalf("duplicate recovered sequence %d", record.Seq)
		}
		seen[record.Seq] = struct{}{}
	}
}

func TestPerformanceBudget30K(t *testing.T) {
	if raceDetectorEnabled() {
		t.Skip("timing budget is measured outside race instrumentation")
	}
	path := filepath.Join(t.TempDir(), "performance.wal")
	elapsed, recovered, crashMode := runThirtyThousandScenario(t, path, 256<<10)
	t.Logf("30k mixed wrap + random crash recovery: %s, records=%d, crashMode=%d", elapsed, recovered, crashMode)
	if elapsed > 65*time.Millisecond {
		t.Fatalf("30k scenario took %s, budget 65ms", elapsed)
	}
}

func runThirtyThousandScenario(t *testing.T, path string, capacity int64) (time.Duration, int, int) {
	t.Helper()
	if err := os.RemoveAll(path); err != nil {
		t.Fatal(err)
	}
	start := time.Now()
	rng := rand.New(rand.NewSource(20261210))
	writer, _, err := wal.OpenWithReport(wal.Config{
		Path:       path,
		Capacity:   capacity,
		MaxPayload: 512,
	})
	if err != nil {
		t.Fatal(err)
	}
	payload := make([]byte, 512)
	const total = 30000
	lastPayloadSize := 0
	for i := 0; i < total; i++ {
		size := 1 + rng.Intn(240)
		if _, err := rng.Read(payload[:size]); err != nil {
			t.Fatal(err)
		}
		lastPayloadSize = size
		if _, err := writer.Append(payload[:size]); err != nil {
			t.Fatalf("append %d: %v", i, err)
		}
	}
	finalState := writer.State()
	lastFrameLength := int64(32 + lastPayloadSize + 4)
	lastFrameStart := finalState.WriteOffset - lastFrameLength
	if err := writer.Close(); err != nil {
		t.Fatal(err)
	}

	crashMode := rng.Intn(3)
	switch crashMode {
	case 1:
		damage, err := os.OpenFile(path, os.O_RDWR, 0)
		if err != nil {
			t.Fatal(err)
		}
		offset := wal.DataOffset() + lastFrameStart + int64(rng.Intn(int(lastFrameLength)))
		if _, err := damage.WriteAt([]byte{0}, offset); err != nil {
			_ = damage.Close()
			t.Fatal(err)
		}
		if err := damage.Close(); err != nil {
			t.Fatal(err)
		}
	case 2:
		target := wal.DataOffset() + lastFrameStart + int64(rng.Intn(int(lastFrameLength)))
		if err := os.Truncate(path, target); err != nil {
			t.Fatal(err)
		}
	}

	report, err := wal.Recover(path)
	if err != nil {
		t.Fatal(err)
	}
	elapsed := time.Since(start)
	assertChain(t, report)
	return elapsed, len(report.Records), crashMode
}

func copyFile(src, dst string) error {
	input, err := os.ReadFile(src)
	if err != nil {
		return err
	}
	return os.WriteFile(dst, input, 0o644)
}

func injectRandomDataDamage(t *testing.T, path string, rng *rand.Rand) {
	t.Helper()
	file, err := os.OpenFile(path, os.O_RDWR, 0)
	if err != nil {
		t.Fatal(err)
	}
	defer file.Close()
	info, err := file.Stat()
	if err != nil {
		t.Fatal(err)
	}
	dataStart := wal.DataOffset()
	dataLength := info.Size() - dataStart
	if dataLength <= 0 {
		return
	}
	switch rng.Intn(3) {
	case 0:
		target := dataStart + int64(rng.Int63n(dataLength+1))
		if err := file.Truncate(target); err != nil {
			t.Fatal(err)
		}
	case 1:
		offset := dataStart + int64(rng.Int63n(dataLength))
		if _, err := file.WriteAt([]byte{0}, offset); err != nil {
			t.Fatal(err)
		}
	case 2:
		start := dataStart + int64(rng.Int63n(dataLength))
		length := 1 + rng.Intn(64)
		if start+int64(length) > info.Size() {
			length = int(info.Size() - start)
		}
		if _, err := file.WriteAt(make([]byte, length), start); err != nil {
			t.Fatal(err)
		}
	}
}
