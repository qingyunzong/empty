package tsrange_test

import (
	"errors"
	"testing"

	tsrange "prescreen.local/ps-6374a9043f"
)

func TestExternalImportAndPublicAPI(t *testing.T) {
	store, err := tsrange.Open(tsrange.Options{Dir: t.TempDir()})
	if err != nil {
		t.Fatalf("Open: %v", err)
	}

	sequence, err := store.Append(tsrange.Record{
		Timestamp: 1_000,
		EntityID:  "external-entity",
		Value:     1.5,
	})
	if err != nil {
		t.Fatalf("Append: %v", err)
	}
	if sequence != 1 {
		t.Fatalf("sequence = %d, want 1", sequence)
	}

	rows, err := store.QueryRange(1_000, 1_001)
	if err != nil {
		t.Fatalf("QueryRange: %v", err)
	}
	if len(rows) != 1 || rows[0] != (tsrange.Record{Timestamp: 1_000, EntityID: "external-entity", Value: 1.5}) {
		t.Fatalf("unexpected rows: %+v", rows)
	}

	entityRows, err := store.QueryEntityRange("external-entity", 1_000, 1_001)
	if err != nil || len(entityRows) != 1 {
		t.Fatalf("QueryEntityRange = %d rows, err=%v", len(entityRows), err)
	}

	stats := store.Stats()
	if stats.Records != 1 || stats.IndexEntries != 1 || stats.IndexBytes <= 0 {
		t.Fatalf("unexpected stats: %+v", stats)
	}

	if err := store.Close(); err != nil {
		t.Fatalf("Close: %v", err)
	}
	if _, err := store.Append(tsrange.Record{}); !errors.Is(err, tsrange.ErrClosed) {
		t.Fatalf("Append after Close error = %v, want tsrange.ErrClosed", err)
	}
}
