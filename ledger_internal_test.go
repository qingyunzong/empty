package diskbuffer

import (
	"os"
	"path/filepath"
	"testing"
)

func TestLedgerDualPageAlternationAndCorruptPageFallback(t *testing.T) {
	dir := t.TempDir()
	store := newLedgerStore(dir)
	state := &LedgerState{FormatVersion: 1}

	for sequence := uint64(1); sequence <= 5; sequence++ {
		state.NextRecordID = sequence * 10
		if err := store.save(state); err != nil {
			t.Fatalf("save ledger sequence %d: %v", sequence, err)
		}
	}

	loaded, err := store.load()
	if err != nil {
		t.Fatalf("load alternating pages: %v", err)
	}
	if loaded.Sequence != 5 || loaded.NextRecordID != 50 {
		t.Fatalf("loaded state sequence=%d next=%d", loaded.Sequence, loaded.NextRecordID)
	}

	newestSlot := (loaded.Sequence - 1) % 2
	if err := os.WriteFile(store.paths[newestSlot], []byte("torn-page"), 0o644); err != nil {
		t.Fatalf("corrupt newest page: %v", err)
	}

	fallback, err := store.load()
	if err != nil {
		t.Fatalf("load after corrupt newest page: %v", err)
	}
	if fallback.Sequence != 4 || fallback.NextRecordID != 40 {
		t.Fatalf("fallback state sequence=%d next=%d, want 4/40", fallback.Sequence, fallback.NextRecordID)
	}

	if err := store.save(fallback); err != nil {
		t.Fatalf("rewrite ledger after fallback: %v", err)
	}
	recovered, err := store.load()
	if err != nil {
		t.Fatalf("reload rewritten ledger: %v", err)
	}
	if recovered.Sequence != 5 || recovered.NextRecordID != 40 {
		t.Fatalf("rewritten state sequence=%d next=%d", recovered.Sequence, recovered.NextRecordID)
	}

	if entries, err := os.ReadDir(dir); err != nil {
		t.Fatalf("read ledger dir: %v", err)
	} else {
		for _, entry := range entries {
			if filepath.Ext(entry.Name()) == ".tmp" {
				t.Fatalf("temporary ledger file left behind: %s", entry.Name())
			}
		}
	}
}
