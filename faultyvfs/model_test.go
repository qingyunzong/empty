package faultyvfs

import (
	"bytes"
	"testing"
)

func TestLogRoundTripAndTornTail(t *testing.T) {
	data := append(EncodeLogFrame(0, []byte("a")), EncodeLogFrame(1, []byte("b"))...)
	records, violations := ParseLog(data)
	if len(records) != 2 || len(violations) != 0 {
		t.Fatalf("clean parse: records=%d violations=%v", len(records), violations)
	}
	// A torn tail (truncated mid-frame) yields the valid prefix plus one
	// ViolationLogTorn, never a panic or false success.
	torn := append([]byte{}, data[:len(data)-6]...)
	records, violations = ParseLog(torn)
	if len(records) != 1 || len(violations) != 1 || violations[0].Kind != ViolationLogTorn {
		t.Fatalf("torn parse: records=%d violations=%v", len(records), violations)
	}
	// Corrupting a CRC inside an otherwise full frame is detected.
	corrupt := append([]byte{}, data...)
	corrupt[20] ^= 0xFF
	if _, violations = ParseLog(corrupt); len(violations) != 1 || violations[0].Kind != ViolationLogChecksum {
		t.Fatalf("checksum parse: %v", violations)
	}
}

func TestLogModelDetectsMissingFileAndHoles(t *testing.T) {
	v := New(Options{})
	f, _ := v.Create("/wal")
	_, _ = f.Write(EncodeLogFrame(0, []byte("x")))
	_ = f.Sync()
	// Parent directory deliberately not synced: file can vanish.
	report := v.Crash(CrashOptions{Seed: 2})
	model := LogModel{RequireContiguous: true}
	found := false
	for _, violations := range model.CheckAll(report, "/wal") {
		for _, vio := range violations {
			if vio.Kind == ViolationLogTorn && bytes.Contains([]byte(vio.Detail), []byte("absent")) {
				found = true
			}
		}
	}
	if !found {
		t.Fatal("LogModel must flag the vanished log directory entry")
	}

	// Hole detection on an in-memory image.
	gappy := append(EncodeLogFrame(0, nil), EncodeLogFrame(2, nil)...)
	img := &CrashImage{Files: map[string][]byte{"/wal": gappy}}
	if _, violations := (LogModel{RequireContiguous: true}).Check(img, "/wal"); len(violations) == 0 {
		t.Fatal("expected sequence-hole violation")
	}
}

func TestLogModelDurabilityGap(t *testing.T) {
	complete := EncodeLogFrame(0, []byte("only-one"))
	img := &CrashImage{Files: map[string][]byte{"/wal": complete}}
	_, violations := (LogModel{Acked: 3}).Check(img, "/wal")
	if len(violations) != 1 || violations[0].Kind != ViolationDurability {
		t.Fatalf("expected durability gap, got %v", violations)
	}
}

func TestTableModelRoundTripAndCorruption(t *testing.T) {
	entries := []KV{
		{Key: []byte("a"), Value: []byte("1")},
		{Key: []byte("b"), Value: []byte("2")},
		{Key: []byte("c"), Value: []byte("3")},
	}
	data := EncodeTable(entries)
	parsed, violations := ParseTable(data)
	if len(parsed) != 3 || len(violations) != 0 {
		t.Fatalf("clean table parse failed: %v", violations)
	}
	// Corrupt a value byte inside frame two; CRC must catch it.
	corrupt := append([]byte{}, data...)
	frame0 := 8 + len(entries[0].Key) + len(entries[0].Value) + tableFooter
	corrupt[frame0+8] ^= 0xFF
	if _, violations = ParseTable(corrupt); len(violations) != 1 || violations[0].Kind != ViolationTableChecksum {
		t.Fatalf("expected table checksum violation, got %v", violations)
	}

	// Unsorted keys are rejected.
	bad := EncodeTable([]KV{{Key: []byte("z")}, {Key: []byte("a")}})
	img := &CrashImage{Files: map[string][]byte{"/t.sst": bad}}
	if _, violations = (TableModel{}).Check(img, "/t.sst"); len(violations) == 0 {
		t.Fatal("expected key-order violation")
	}

	// Missing table (lost rename) is a dedicated violation.
	empty := &CrashImage{Files: map[string][]byte{}}
	if _, violations = (TableModel{RequireEntries: 3}).Check(empty, "/t.sst"); violations[0].Kind != ViolationTableMissing {
		t.Fatalf("expected missing-table violation, got %v", violations)
	}
}

func TestManifestDanglingReference(t *testing.T) {
	table := EncodeTable([]KV{{Key: []byte("k"), Value: []byte("v")}})
	manifest := EncodeLogFrame(0, []byte("/1.sst"))
	img := &CrashImage{
		Files: map[string][]byte{
			"/manifest": manifest,
			// /1.sst intentionally absent.
			"/other.sst": table,
		},
	}
	mm := ManifestModel{ManifestPath: "/manifest"}
	violations := mm.Check(img)
	found := false
	for _, vio := range violations {
		if vio.Kind == ViolationManifestDangling {
			found = true
		}
	}
	if !found {
		t.Fatalf("expected dangling manifest reference, got %v", violations)
	}

	// When the referenced table exists and is valid, the manifest is clean.
	img.Files["/1.sst"] = table
	if violations = mm.Check(img); len(violations) != 0 {
		t.Fatalf("healthy manifest must be clean, got %v", violations)
	}
}
