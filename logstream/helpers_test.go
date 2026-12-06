package logstream_test

import (
	"math/rand"
	"sort"
	"strings"
	"testing"
	"time"

	"prescreen.local/ps-e725b52731/logstream"
)

var testBaseTime = time.Date(2026, 12, 7, 0, 0, 0, 0, time.UTC)

const testAlphabet = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"

type tableRecord struct {
	fingerprint uint64
	entry       logstream.Entry
}

type tableKey struct {
	fingerprint uint64
	timestamp   int64
	line        string
}

func tableKeyOf(record tableRecord) tableKey {
	return tableKey{
		fingerprint: record.fingerprint,
		timestamp:   record.entry.Timestamp.UnixNano(),
		line:        record.entry.Line,
	}
}

func compareTestEntries(left, right logstream.Entry) int {
	if comparison := left.Timestamp.Compare(right.Timestamp); comparison != 0 {
		return comparison
	}
	return strings.Compare(left.Line, right.Line)
}

// sortTable is the independent single-table oracle used to verify the heap
// merge. It mirrors the package's total deterministic order.
func sortTable(records []tableRecord, direction logstream.Direction, deduplicate bool) []logstream.Entry {
	values := records
	if deduplicate {
		seen := make(map[tableKey]struct{}, len(records))
		unique := make([]tableRecord, 0, len(records))
		for _, record := range records {
			key := tableKeyOf(record)
			if _, ok := seen[key]; ok {
				continue
			}
			seen[key] = struct{}{}
			unique = append(unique, record)
		}
		values = unique
	}

	sort.SliceStable(values, func(i, j int) bool {
		comparison := compareTestEntries(values[i].entry, values[j].entry)
		if direction == logstream.Backward {
			comparison = -comparison
		}
		if comparison != 0 {
			return comparison < 0
		}
		if direction == logstream.Forward {
			return values[i].fingerprint < values[j].fingerprint
		}
		return values[i].fingerprint > values[j].fingerprint
	})

	result := make([]logstream.Entry, len(values))
	for i, record := range values {
		result[i] = record.entry
	}
	return result
}

func deterministicConfig(clock *time.Time) logstream.Config {
	return logstream.Config{
		Now:                     func() time.Time { return *clock },
		MaxUnorderedWindow:      10 * time.Minute,
		MaxChunkCompressedBytes: 1 << 30,
		MaxChunkAge:             time.Hour,
		ChunkIdlePeriod:         time.Hour,
	}
}

func newTestEngine(t *testing.T, config logstream.Config) *logstream.Engine {
	t.Helper()
	engine, err := logstream.NewEngine(config)
	if err != nil {
		t.Fatalf("NewEngine returned error: %v", err)
	}
	return engine
}

func mustAppend(t *testing.T, engine *logstream.Engine, labels logstream.Labels, timestamp time.Time, line string) *logstream.AppendResult {
	t.Helper()
	result, err := engine.Append(labels, logstream.Entry{Timestamp: timestamp, Line: line})
	if err != nil {
		t.Fatalf("Append line %q at %s failed: %v", line, timestamp.Format(time.RFC3339Nano), err)
	}
	if result == nil || !result.Accepted {
		t.Fatalf("Append line %q was not accepted: result=%+v", line, result)
	}
	return result
}

func mustCollectQuery(t *testing.T, engine *logstream.Engine, options logstream.QueryOptions) []logstream.Entry {
	t.Helper()
	iterator, err := engine.Query(options)
	if err != nil {
		t.Fatalf("Query failed: %v", err)
	}
	entries, err := logstream.Collect(iterator)
	if err != nil {
		t.Fatalf("Collect iterator failed: %v", err)
	}
	return entries
}

func assertEntrySequence(t *testing.T, got, want []logstream.Entry) {
	t.Helper()
	if len(got) != len(want) {
		t.Fatalf("entry count mismatch: got %d, want %d\nGot:  %s\nWant: %s",
			len(got), len(want), formatEntries(got), formatEntries(want))
	}
	for i := range want {
		if !got[i].Timestamp.Equal(want[i].Timestamp) || got[i].Line != want[i].Line {
			t.Fatalf("entry mismatch at index %d:\nGot:  %s %q\nWant: %s %q",
				i, got[i].Timestamp.Format(time.RFC3339Nano), got[i].Line,
				want[i].Timestamp.Format(time.RFC3339Nano), want[i].Line)
		}
	}
}

func formatEntries(entries []logstream.Entry) string {
	parts := make([]string, len(entries))
	for i, entry := range entries {
		parts[i] = entry.Timestamp.Format(time.RFC3339Nano) + " " + entry.Line
	}
	return "[" + strings.Join(parts, "; ") + "]"
}

func randomLine(rng *rand.Rand, length int) string {
	line := make([]byte, length)
	for i := range line {
		line[i] = testAlphabet[rng.Intn(len(testAlphabet))]
	}
	return string(line)
}

func recordsInRange(records []tableRecord, start, end time.Time) []tableRecord {
	filtered := make([]tableRecord, 0, len(records))
	for _, record := range records {
		timestamp := record.entry.Timestamp
		if !start.IsZero() && timestamp.Before(start) {
			continue
		}
		if !end.IsZero() && timestamp.After(end) {
			continue
		}
		filtered = append(filtered, record)
	}
	return filtered
}
