package cleanuplog

import (
	"encoding/json"
	"os"
	"path/filepath"
	"testing"
)

func TestLogAppendReopenAndSequence(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, "cleanup.log")

	log, err := Open(path)
	if err != nil {
		t.Fatal(err)
	}
	first, err := log.Append(Record{Kind: KindBatch, Items: []Item{{Key: "a", Version: 1}}})
	if err != nil {
		t.Fatal(err)
	}
	if first.Seq != 1 {
		t.Fatalf("first seq=%d", first.Seq)
	}
	second, err := log.Append(Record{Kind: KindCompleted, BatchSeq: 1})
	if err != nil {
		t.Fatal(err)
	}
	if second.Seq != 2 {
		t.Fatalf("second seq=%d", second.Seq)
	}
	if err := log.Close(); err != nil {
		t.Fatal(err)
	}

	reopened, err := Open(path)
	if err != nil {
		t.Fatal(err)
	}
	records, err := reopened.ReadAll()
	if err != nil {
		t.Fatal(err)
	}
	if len(records) != 2 {
		t.Fatalf("records=%d", len(records))
	}
	if records[0].BatchID == "" || records[0].Items[0].Key != "a" {
		t.Fatalf("unexpected first record: %+v", records[0])
	}
	next, err := reopened.Append(Record{Kind: KindBatch, Items: []Item{{Key: "b", Version: 7}}})
	if err != nil {
		t.Fatal(err)
	}
	if next.Seq != 3 {
		t.Fatalf("recovered next seq=%d", next.Seq)
	}
	if err := reopened.Close(); err != nil {
		t.Fatal(err)
	}
}

func TestLogRepairsTornTail(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, "cleanup.log")

	log, err := Open(path)
	if err != nil {
		t.Fatal(err)
	}
	valid, err := log.Append(Record{Kind: KindBatch, Items: []Item{{Key: "ok", Version: 1}}})
	if err != nil {
		t.Fatal(err)
	}
	if err := log.Close(); err != nil {
		t.Fatal(err)
	}

	file, err := os.OpenFile(path, os.O_WRONLY|os.O_APPEND, 0o644)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := file.Write([]byte{1, 2, 3, 4}); err != nil {
		t.Fatal(err)
	}
	if err := file.Close(); err != nil {
		t.Fatal(err)
	}

	repaired, err := Open(path)
	if err != nil {
		t.Fatal(err)
	}
	records, err := repaired.ReadAll()
	if err != nil {
		t.Fatal(err)
	}
	if len(records) != 1 || records[0].Seq != valid.Seq {
		t.Fatalf("expected only valid record, got %+v", records)
	}
	info, err := os.Stat(path)
	if err != nil {
		t.Fatal(err)
	}
	expectedSize := int64(8 + len(mustJSONFramePayload(t, valid)))
	if info.Size() != expectedSize {
		t.Fatalf("torn tail not truncated: size=%d expected=%d", info.Size(), expectedSize)
	}
	if err := repaired.Close(); err != nil {
		t.Fatal(err)
	}
}

func mustJSONFramePayload(t *testing.T, record Record) []byte {
	t.Helper()
	payload, err := json.Marshal(record)
	if err != nil {
		t.Fatal(err)
	}
	return payload
}
