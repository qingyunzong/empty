package segstore

import (
	"bytes"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

func testRoot(t *testing.T) string {
	t.Helper()
	dir, err := os.MkdirTemp("", "segstore-*")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { os.RemoveAll(dir) })
	return dir
}

func payload(id string, n int) []byte {
	p := make([]byte, n)
	for i := range p {
		p[i] = byte((i + len(id)) % 251)
	}
	return p
}

func createSeg(t *testing.T, m *Manager, id string) []byte {
	t.Helper()
	p := payload(id, 128+len(id)*7)
	if _, err := m.CreateSegment(id, bytes.NewReader(p)); err != nil {
		t.Fatalf("create %s: %v", id, err)
	}
	return p
}

func reopen(t *testing.T, root string, opts Options) *Manager {
	t.Helper()
	if opts.SweepInterval == 0 {
		opts.SweepInterval = 20 * time.Millisecond
	}
	m, err := Open(root, opts)
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	return m
}

func waitSweep(t *testing.T, m *Manager) {
	t.Helper()
	deadline := time.Now().Add(3 * time.Second)
	for time.Now().Before(deadline) {
		if _, err := m.SweepNow(); err != nil {
			t.Fatalf("sweep: %v", err)
		}
		if m.PendingDeletes() == 0 {
			return
		}
		time.Sleep(5 * time.Millisecond)
	}
	t.Fatalf("sweep did not finish: pending=%d stats=%+v", m.PendingDeletes(), m.Stats())
}

func dataFileExists(root, id string) bool {
	_, err := os.Stat(filepath.Join(root, segmentDataName(id)))
	return err == nil
}

func listOwnedFiles(root string) ([]string, error) {
	entries, err := os.ReadDir(root)
	if err != nil {
		return nil, err
	}
	var out []string
	for _, e := range entries {
		if e.IsDir() || e.Name() == hotLogName {
			continue
		}
		if strings.HasPrefix(e.Name(), dataPrefix) {
			out = append(out, e.Name())
		}
	}
	return out, nil
}

func assertNoResidue(t *testing.T, root string) {
	t.Helper()
	entries, err := os.ReadDir(root)
	if err != nil {
		t.Fatal(err)
	}
	for _, e := range entries {
		if e.IsDir() || e.Name() == hotLogName {
			continue
		}
		if strings.HasPrefix(e.Name(), dataPrefix) && strings.Contains(e.Name(), tmpSuffix) {
			t.Fatalf("temp residue left: %s", e.Name())
		}
	}
	mEntries, err := os.ReadDir(filepath.Join(root, manifestDirName))
	if err != nil {
		t.Fatal(err)
	}
	for _, e := range mEntries {
		if strings.Contains(e.Name(), tmpSuffix) {
			t.Fatalf("manifest temp residue left: %s", e.Name())
		}
	}
}

func assertManifestIDs(t *testing.T, m *Manager, want []string) {
	t.Helper()
	view, err := m.AcquireView()
	if err != nil {
		t.Fatal(err)
	}
	defer view.Close()
	got := make(map[string]bool)
	for _, e := range view.Manifest().Segments {
		got[e.ID] = true
	}
	if len(got) != len(want) {
		t.Fatalf("manifest ids = %v, want %v", got, want)
	}
	for _, id := range want {
		if !got[id] {
			t.Fatalf("manifest missing %s; got %v want %v", id, got, want)
		}
	}
}

func idList(n int) []string {
	out := make([]string, n)
	for i := range out {
		out[i] = fmt.Sprintf("seg-%04d", i)
	}
	return out
}
