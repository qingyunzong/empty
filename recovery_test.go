package tsrange

import (
	"bytes"
	"math"
	"math/rand"
	"os"
	"path/filepath"
	"testing"
)

type logFixture struct {
	dir        string
	path       string
	data       []byte
	boundaries []int64
}

func createLogFixture(t *testing.T, recordCount, checkpoint int) logFixture {
	t.Helper()
	dir := t.TempDir()
	store, err := Open(Options{Dir: dir, CheckpointRecords: checkpoint})
	if err != nil {
		t.Fatalf("Open fixture: %v", err)
	}
	for index := 0; index < recordCount; index++ {
		record := Record{
			Timestamp: int64(index),
			EntityID:  "entity",
			Value:     float64(index),
		}
		if _, err := store.Append(record); err != nil {
			t.Fatalf("Append fixture %d: %v", index, err)
		}
	}
	if err := store.Close(); err != nil {
		t.Fatalf("Close fixture: %v", err)
	}

	path := filepath.Join(dir, defaultFileName)
	data, err := os.ReadFile(path)
	if err != nil {
		t.Fatalf("Read fixture: %v", err)
	}

	file, err := os.Open(path)
	if err != nil {
		t.Fatalf("Open fixture for boundaries: %v", err)
	}
	defer file.Close()

	var boundaries []int64
	header := make([]byte, headerSize)
	offset := int64(0)
	for offset < int64(len(data)) {
		if _, err := readAtFull(file, header, offset); err != nil {
			t.Fatalf("Read fixture header at %d: %v", offset, err)
		}
		parsed, err := parseFrameHeader(header)
		if err != nil {
			t.Fatalf("Parse fixture header at %d: %v", offset, err)
		}
		offset += int64(frameLength(parsed.PayloadLength))
		boundaries = append(boundaries, offset)
	}
	return logFixture{dir: dir, path: path, data: data, boundaries: boundaries}
}

func reopenBytes(t *testing.T, dir string, data []byte, checkpoint int) *Store {
	t.Helper()
	path := filepath.Join(dir, defaultFileName)
	if err := os.WriteFile(path, data, 0o644); err != nil {
		t.Fatalf("Write mutated log: %v", err)
	}
	store, err := Open(Options{Dir: dir, CheckpointRecords: checkpoint})
	if err != nil {
		t.Fatalf("Open mutated log: %v", err)
	}
	return store
}

func assertPrefixRecords(t *testing.T, store *Store, expectedCount int) {
	t.Helper()
	stats := store.Stats()
	if stats.Records != uint64(expectedCount) {
		t.Fatalf("recovered records = %d, want %d", stats.Records, expectedCount)
	}
	records, err := store.Query(QueryOptions{
		Start:        math.MinInt64,
		End:          math.MaxInt64,
		IncludeStart: true,
		IncludeEnd:   true,
	})
	if err != nil {
		t.Fatalf("Query recovered records: %v", err)
	}
	if len(records) != expectedCount {
		t.Fatalf("queried records = %d, want %d", len(records), expectedCount)
	}
	for index, record := range records {
		if record.Timestamp != int64(index) {
			t.Fatalf("record %d timestamp = %d, want %d", index, record.Timestamp, index)
		}
		if record.EntityID != "entity" || record.Value != float64(index) {
			t.Fatalf("record %d payload changed: %+v", index, record)
		}
	}
}

func TestRecoveryTruncatedTail(t *testing.T) {
	fixture := createLogFixture(t, 1000, 32)
	rng := rand.New(rand.NewSource(9173))

	lengths := []int{0, 1, headerSize - 1, headerSize, headerSize + 1}
	for index, boundary := range fixture.boundaries {
		if index%47 == 0 || index == len(fixture.boundaries)-1 {
			lengths = append(lengths, int(boundary), int(boundary)-1)
		}
	}
	for index := 0; index < 120; index++ {
		lengths = append(lengths, rng.Intn(len(fixture.data)+1))
	}

	for _, length := range lengths {
		if length < 0 || length > len(fixture.data) {
			continue
		}
		store := reopenBytes(t, fixture.dir, fixture.data[:length], 32)
		stats := store.Stats()
		assertPrefixRecords(t, store, int(stats.Records))

		info, err := os.Stat(fixture.path)
		if err != nil {
			t.Fatalf("Stat repaired log: %v", err)
		}
		if info.Size() != stats.Recovery.ValidBytes {
			t.Fatalf("repaired size = %d, want valid boundary %d", info.Size(), stats.Recovery.ValidBytes)
		}
		if stats.Recovery.ValidBytes > int64(length) {
			t.Fatalf("valid bytes %d exceed truncated length %d", stats.Recovery.ValidBytes, length)
		}
		if err := store.Close(); err != nil {
			t.Fatalf("Close repaired store: %v", err)
		}
	}
}

func TestRecoveryRandomBitFlips(t *testing.T) {
	fixture := createLogFixture(t, 1000, 32)
	rng := rand.New(rand.NewSource(20261212))

	for iteration := 0; iteration < 300; iteration++ {
		mutated := bytes.Clone(fixture.data)
		position := rng.Intn(len(mutated))
		mutated[position] ^= byte(1 << uint(rng.Intn(8)))

		store := reopenBytes(t, fixture.dir, mutated, 32)
		stats := store.Stats()
		assertPrefixRecords(t, store, int(stats.Records))
		if stats.Recovery.TruncatedBytes < 0 {
			t.Fatalf("negative truncation report: %+v", stats.Recovery)
		}
		if err := store.Close(); err != nil {
			t.Fatalf("Close mutated store: %v", err)
		}
	}
}

func TestRecoverySpecificMiddleCorruption(t *testing.T) {
	fixture := createLogFixture(t, 1000, 32)
	frame500Start := fixture.boundaries[499]
	if frame500Start != int64(500*frameLength(minPayloadSize+len("entity"))) {
		t.Fatalf("unexpected frame 500 offset %d", frame500Start)
	}

	cases := []struct {
		name     string
		mutate   func([]byte)
		truncate int64
	}{
		{
			name: "payload bit flip",
			mutate: func(data []byte) {
				data[frame500Start+headerSize+4] ^= 0x80
			},
		},
		{
			name: "length header bit flip",
			mutate: func(data []byte) {
				data[frame500Start+offsetPayloadLen+3] ^= 0x01
			},
		},
		{
			name: "header crc bit flip",
			mutate: func(data []byte) {
				data[frame500Start+offsetHeaderCRC] ^= 0xff
			},
		},
		{
			name: "frame crc bit flip",
			mutate: func(data []byte) {
				footerOffset := frame500Start + headerSize + int64(minPayloadSize+len("entity"))
				data[footerOffset] ^= 0x01
			},
		},
		{
			name:     "partial frame truncation",
			truncate: frame500Start + headerSize + 10,
		},
		{
			name:     "exact frame boundary truncation",
			truncate: frame500Start,
		},
	}

	for _, testCase := range cases {
		t.Run(testCase.name, func(t *testing.T) {
			var damaged []byte
			if testCase.truncate > 0 {
				damaged = bytes.Clone(fixture.data[:testCase.truncate])
			} else {
				damaged = bytes.Clone(fixture.data)
				testCase.mutate(damaged)
			}

			store := reopenBytes(t, fixture.dir, damaged, 32)
			defer func() { _ = store.Close() }()
			stats := store.Stats()
			if stats.Records != 500 {
				t.Fatalf("Records = %d, want 500; recovery=%+v", stats.Records, stats.Recovery)
			}
			wantCorruptOffset := frame500Start
			if testCase.truncate == frame500Start {
				wantCorruptOffset = 0
			}
			if stats.Recovery.CorruptOffset != wantCorruptOffset {
				t.Fatalf("CorruptOffset = %d, want %d; reason=%s", stats.Recovery.CorruptOffset, frame500Start, stats.Recovery.Reason)
			}
			if stats.Recovery.ValidBytes != frame500Start {
				t.Fatalf("ValidBytes = %d, want %d", stats.Recovery.ValidBytes, frame500Start)
			}
			if testCase.truncate == frame500Start && stats.Recovery.TruncatedBytes != 0 {
				t.Fatalf("exact boundary truncation reported %d truncated bytes", stats.Recovery.TruncatedBytes)
			}
			if testCase.truncate != frame500Start && stats.Recovery.TruncatedBytes <= 0 {
				t.Fatalf("damaged case reported no truncated bytes: %+v", stats.Recovery)
			}
			records, err := store.QueryRange(0, 500)
			if err != nil {
				t.Fatalf("QueryRange: %v", err)
			}
			if len(records) != 500 || records[499].Timestamp != 499 {
				t.Fatalf("prefix query returned %d records, last=%+v", len(records), records)
			}

			info, err := os.Stat(fixture.path)
			if err != nil {
				t.Fatal(err)
			}
			if info.Size() != frame500Start {
				t.Fatalf("on-disk size = %d, want %d", info.Size(), frame500Start)
			}
		})
	}
}

func TestOutOfOrderTimestampsUseFullScan(t *testing.T) {
	store := newTestStore(t, 2)
	timestamps := []int64{100, 0, 50, 200, 25}
	for index, timestamp := range timestamps {
		if _, err := store.Append(Record{Timestamp: timestamp, EntityID: "out-of-order", Value: float64(index)}); err != nil {
			t.Fatalf("Append %d: %v", index, err)
		}
	}
	if store.Stats().MonotonicTimestamps {
		t.Fatal("expected out-of-order append to disable fast index path")
	}

	records, err := store.QueryRange(0, 60)
	if err != nil {
		t.Fatal(err)
	}
	if len(records) != 3 {
		t.Fatalf("count = %d, want timestamps 0,25,50", len(records))
	}
	if records[0].Timestamp != 0 || records[1].Timestamp != 25 || records[2].Timestamp != 50 {
		t.Fatalf("sorted records = %v", records)
	}

	dir := store.Path()[:len(store.Path())-len(defaultFileName)-1]
	if err := store.Close(); err != nil {
		t.Fatal(err)
	}
	reopened, err := Open(Options{Dir: dir, CheckpointRecords: 2})
	if err != nil {
		t.Fatal(err)
	}
	defer func() { _ = reopened.Close() }()
	if reopened.Stats().MonotonicTimestamps {
		t.Fatal("recovery should retain non-monotonic detection")
	}
	records, err = reopened.QueryRange(0, 60)
	if err != nil {
		t.Fatal(err)
	}
	if len(records) != 3 || records[0].Timestamp != 0 || records[2].Timestamp != 50 {
		t.Fatalf("reopened out-of-order query = %v", records)
	}
}

func FuzzOpenRepairNoPanic(f *testing.F) {
	f.Add([]byte{})
	f.Add([]byte("TSR1"))
	f.Add(bytes.Repeat([]byte{0xff}, 128))
	f.Add(bytes.Repeat([]byte{0x00}, 4096))

	f.Fuzz(func(t *testing.T, data []byte) {
		dir := t.TempDir()
		path := filepath.Join(dir, defaultFileName)
		if err := os.WriteFile(path, data, 0o644); err != nil {
			t.Fatal(err)
		}
		store, err := Open(Options{Dir: dir, CheckpointRecords: 16})
		if err != nil {
			return
		}
		defer func() { _ = store.Close() }()

		stats := store.Stats()
		if stats.ValidBytes > int64(len(data)) {
			t.Fatalf("valid bytes %d exceed input %d", stats.ValidBytes, len(data))
		}
		records, err := store.Query(QueryOptions{
			Start:        math.MinInt64,
			End:          math.MaxInt64,
			IncludeStart: true,
			IncludeEnd:   true,
		})
		if err != nil {
			t.Fatalf("query repaired fuzz log: %v", err)
		}
		if uint64(len(records)) != stats.Records {
			t.Fatalf("query count %d != records %d", len(records), stats.Records)
		}
	})
}
