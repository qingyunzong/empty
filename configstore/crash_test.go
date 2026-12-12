package configstore

import (
	"errors"
	"os"
	"path/filepath"
	"strconv"
	"testing"
	"time"
)

func appendWALBytes(t *testing.T, path string, payload []byte) {
	t.Helper()
	file, err := os.OpenFile(path, os.O_WRONLY|os.O_APPEND, 0o600)
	if err != nil {
		t.Fatalf("open WAL for append: %v", err)
	}
	defer file.Close()
	if _, err := file.Write(payload); err != nil {
		t.Fatalf("append WAL bytes: %v", err)
	}
}

func TestWALTornAndCorruptTailRecovery(t *testing.T) {
	dir := t.TempDir()
	store, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	for version := 1; version <= 10; version++ {
		commitMust(t, store, Set("/marker", []byte(strconv.Itoa(version))))
	}
	if err := store.Close(); err != nil {
		t.Fatal(err)
	}

	walPath := filepath.Join(dir, walFileName)
	tornFrame := encodeFrame(make([]byte, 1024))[:frameHeaderSize+8]
	appendWALBytes(t, walPath, tornFrame)

	recovered, err := Open(dir)
	if err != nil {
		t.Fatalf("open after torn tail: %v", err)
	}
	if recovered.Current().Version() != 10 {
		t.Fatalf("version after torn tail = %d, want 10", recovered.Current().Version())
	}
	requireValue(t, recovered.Current(), "/marker", "10")
	if err := recovered.Close(); err != nil {
		t.Fatal(err)
	}

	badPayload, err := encodeBatchPayload(11, time.Now(), []Change{
		Set("/marker", []byte("11")),
	})
	if err != nil {
		t.Fatal(err)
	}
	badFrame := encodeFrame(badPayload)
	badFrame[frameHeaderSize] ^= 0xFF
	appendWALBytes(t, walPath, badFrame)

	corruptRecovered, err := Open(dir)
	if err != nil {
		t.Fatalf("open after corrupt tail: %v", err)
	}
	if corruptRecovered.Current().Version() != 10 {
		t.Fatalf("version after corrupt tail = %d, want 10", corruptRecovered.Current().Version())
	}
	requireValue(t, corruptRecovered.Current(), "/marker", "10")
	if err := corruptRecovered.Close(); err != nil {
		t.Fatal(err)
	}

	recoveredAgain, err := Open(dir)
	if err != nil {
		t.Fatalf("reopen before new commit: %v", err)
	}
	nextVersion, err := recoveredAgain.Commit([]Change{Set("/marker", []byte("11"))})
	if err != nil {
		t.Fatalf("commit after recovery: %v", err)
	}
	if nextVersion != 11 {
		t.Fatalf("next version = %d, want 11", nextVersion)
	}
	requireValue(t, recoveredAgain.Current(), "/marker", "11")
	if err := recoveredAgain.Close(); err != nil {
		t.Fatal(err)
	}

	final, err := Open(dir)
	if err != nil {
		t.Fatalf("final reopen: %v", err)
	}
	defer func() { _ = final.Close() }()
	if final.Current().Version() != 11 {
		t.Fatalf("final version = %d, want 11", final.Current().Version())
	}
	requireValue(t, final.Current(), "/marker", "11")
	if _, err := final.Version(12); !errors.Is(err, ErrVersionNotFound) {
		t.Fatalf("version 12 exists after truncated bad record: %v", err)
	}
}
