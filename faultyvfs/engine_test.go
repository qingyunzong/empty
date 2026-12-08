package faultyvfs

import (
	"fmt"
	"testing"
)

// walEngine is a minimal append-only record engine built on the Faulty VFS.
type walEngine struct {
	vfs   *VFS
	log   *File
	acked int
	safe  bool // safe performs fsync + dir sync; buggy skips barriers
	seq   uint64
}

func newWALEngine(t *testing.T, safe bool) *walEngine {
	t.Helper()
	v := New(Options{})
	f, err := v.OpenFile("/wal", O_CREATE|O_RDWR|O_APPEND)
	if err != nil {
		t.Fatal(err)
	}
	if safe {
		if err := f.Sync(); err != nil {
			t.Fatal(err)
		}
		if err := v.SyncDir("/"); err != nil {
			t.Fatal(err)
		}
	}
	return &walEngine{vfs: v, log: f, safe: safe}
}

func (e *walEngine) append(payload []byte) {
	frame := EncodeLogFrame(e.seq, payload)
	if _, err := e.log.Write(frame); err != nil {
		panic(err)
	}
	if e.safe {
		if err := e.log.Sync(); err != nil {
			panic(err)
		}
	}
	// Application considers the record durable once the write returns.
	e.acked++
	e.seq++
}

func (e *walEngine) crash() *CrashReport {
	return e.vfs.Crash(CrashOptions{Seed: 42, ExtraRandom: 24})
}

func TestWALEngineSafetyContrast(t *testing.T) {
	const records = 20

	safe := newWALEngine(t, true)
	for i := 0; i < records; i++ {
		safe.append([]byte(fmt.Sprintf("rec-%d", i)))
	}
	safeReport := safe.crash()
	model := LogModel{RequireContiguous: true, StartSeq: 0, Acked: records}
	if bad := model.CheckAll(safeReport, "/wal"); len(bad) != 0 {
		t.Fatalf("safe engine must survive every legal crash, got %v", bad)
	}

	buggy := newWALEngine(t, false)
	for i := 0; i < records; i++ {
		buggy.append([]byte(fmt.Sprintf("rec-%d", i)))
	}
	buggyReport := buggy.crash()
	bad := model.CheckAll(buggyReport, "/wal")
	if len(bad) == 0 {
		t.Fatal("buggy engine must violate an invariant in at least one image")
	}

	// The report must localize the root cause to concrete missing barriers.
	located := buggyReport.Locate("/wal")
	sawUnsyncedWrite, sawUnsyncedCreate := false, false
	for _, op := range located {
		switch op.Kind {
		case OpWrite:
			sawUnsyncedWrite = true
		case OpCreate:
			sawUnsyncedCreate = true
		}
	}
	if !sawUnsyncedWrite {
		t.Fatalf("framework must locate unsynced writes in journal: %+v", located)
	}
	if !sawUnsyncedCreate {
		t.Fatalf("framework must locate the unsynced create in journal: %+v", located)
	}

	// Every violation category observed must be one the weak-ordering model
	// actually permits (never an impossible state).
	legal := map[ViolationKind]bool{
		ViolationLogTorn: true, ViolationLogChecksum: true,
		ViolationLogHole: true, ViolationDurability: true,
		ViolationLogGarbage: true,
	}
	for _, violations := range bad {
		for _, vio := range violations {
			if !legal[vio.Kind] {
				t.Fatalf("engine cannot produce illegal violation %s", vio.Kind)
			}
		}
	}
}

// tableEngine flushes an immutable sorted table via temp file + rename.
type tableEngine struct {
	vfs  *VFS
	safe bool
}

func (e *tableEngine) flush(name string, entries []KV) {
	tmp := name + ".tmp"
	f, err := e.vfs.Create(tmp)
	if err != nil {
		panic(err)
	}
	if _, err := f.Write(EncodeTable(entries)); err != nil {
		panic(err)
	}
	if e.safe {
		// Correct order: sync file contents, then rename, then sync the
		// parent directory so the rename cannot disappear on power loss.
		if err := f.Sync(); err != nil {
			panic(err)
		}
		if err := f.Close(); err != nil {
			panic(err)
		}
		if err := e.vfs.Rename(tmp, name); err != nil {
			panic(err)
		}
		if err := e.vfs.SyncDir("/"); err != nil {
			panic(err)
		}
		return
	}
	// Buggy path: close and rename without any sync barrier.
	_ = f.Close()
	if err := e.vfs.Rename(tmp, name); err != nil {
		panic(err)
	}
}

func TestTableEnginePublishContrast(t *testing.T) {
	entries := []KV{
		{Key: []byte("alpha"), Value: []byte("1")},
		{Key: []byte("beta"), Value: []byte("2")},
	}

	safeVFS := New(Options{})
	safeEngine := &tableEngine{vfs: safeVFS, safe: true}
	safeEngine.flush("/t1.sst", entries)
	safeReport := safeVFS.Crash(CrashOptions{Seed: 7, ExtraRandom: 16})
	tableModel := TableModel{RequireEntries: len(entries)}
	if bad := tableModel.CheckAll(safeReport, "/t1.sst"); len(bad) != 0 {
		t.Fatalf("safe table publish must be crash-stable, got %v", bad)
	}

	buggyVFS := New(Options{})
	buggyEngine := &tableEngine{vfs: buggyVFS, safe: false}
	buggyEngine.flush("/t2.sst", entries)
	buggyReport := buggyVFS.Crash(CrashOptions{Seed: 7, ExtraRandom: 16})
	bad := tableModel.CheckAll(buggyReport, "/t2.sst")
	if len(bad) == 0 {
		t.Fatal("buggy table publish must lose or corrupt the table in some image")
	}
	// Localization must name the rename or create that lacked a dir sync.
	if located := buggyReport.Locate("/t2.sst"); len(located) == 0 {
		t.Fatal("report must localize the unsynced table publish")
	}
}
