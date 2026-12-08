package deletion

import (
	"encoding/binary"
	"errors"
	"os"
	"path/filepath"
	"runtime"
	"sync"
	"testing"
)

func newTestStore(t *testing.T, opts *Options) *Store {
	t.Helper()
	s, err := Open(t.TempDir(), opts)
	if err != nil {
		t.Fatalf("open: %v", err)
	}
	t.Cleanup(func() { _ = s.Close() })
	return s
}

func reopenStore(t *testing.T, s *Store) *Store {
	t.Helper()
	dir := s.dir
	if err := s.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}
	r, err := Open(dir, nil)
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	t.Cleanup(func() { _ = r.Close() })
	return r
}

func TestWALRecordRoundTrip(t *testing.T) {
	rec := walRecord{
		seq:          42,
		typ:          recDeleteRows,
		flag:         flagRows,
		blockID:      "row-group-7",
		blockVersion: 3,
		payload:      encodeRows([]uint32{1, 5, 99, 1 << 20}),
	}
	frame := encodeWalRecord(rec)
	got, n, err := decodeWalRecord(frame)
	if err != nil {
		t.Fatalf("decode: %v", err)
	}
	if n != len(frame) {
		t.Fatalf("consumed %d of %d bytes", n, len(frame))
	}
	if got.seq != rec.seq || got.typ != rec.typ || got.flag != rec.flag ||
		got.blockID != rec.blockID || got.blockVersion != rec.blockVersion {
		t.Fatalf("header mismatch: %+v", got)
	}
	rows, err := decodeRows(got.payload)
	if err != nil || len(rows) != 4 || rows[3] != 1<<20 {
		t.Fatalf("payload mismatch: %v %v", rows, err)
	}

	tampered := append([]byte(nil), frame...)
	tampered[recHeader+2] ^= 0xFF
	if _, _, err := decodeWalRecord(tampered); !errors.Is(err, errCorruptRecord) {
		t.Fatalf("expected CRC error, got %v", err)
	}
	if _, _, err := decodeWalRecord(frame[:len(frame)-3]); !errors.Is(err, errTornRecord) {
		t.Fatalf("expected torn error, got %v", err)
	}
}

func TestDeletePersistAndReopen(t *testing.T) {
	dir := t.TempDir()
	s, err := Open(dir, nil)
	if err != nil {
		t.Fatalf("open: %v", err)
	}
	const block = "block-a"
	if _, err := s.DeleteMany(block, []uint32{10, 4, 10, 2}); err != nil {
		t.Fatalf("delete: %v", err)
	}
	if v, err := s.BlockVersion(block); err != nil || v != 1 {
		t.Fatalf("version = %d, err %v", v, err)
	}
	if n, _ := s.DeletedCount(block); n != 3 {
		t.Fatalf("count = %d, want 3", n)
	}
	if ok, _ := s.IsDeleted(block, 4); !ok {
		t.Fatal("row 4 should be deleted")
	}
	if ok, _ := s.IsDeleted(block, 5); ok {
		t.Fatal("row 5 should be live")
	}
	if err := s.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}

	reopened, err := Open(dir, nil)
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	defer reopened.Close()
	for _, row := range []uint32{2, 4, 10} {
		if ok, _ := reopened.IsDeleted(block, row); !ok {
			t.Fatalf("row %d resurrected after reopen", row)
		}
	}
	if n, _ := reopened.DeletedCount(block); n != 3 {
		t.Fatalf("reopened count = %d", n)
	}
}

func TestSnapshotIsolation(t *testing.T) {
	s := newTestStore(t, nil)
	const block = "b"
	if _, err := s.DeleteMany(block, []uint32{1, 2, 3}); err != nil {
		t.Fatal(err)
	}
	snap, err := s.Snapshot()
	if err != nil {
		t.Fatal(err)
	}
	before := snap.Seq()

	if _, err := s.DeleteMany(block, []uint32{4, 5, 6}); err != nil {
		t.Fatal(err)
	}
	if snap.Seq() != before {
		t.Fatal("snapshot sequence changed")
	}
	for _, row := range []uint32{4, 5, 6} {
		if snap.IsDeleted(block, row) {
			t.Fatalf("row %d leaked into old snapshot", row)
		}
	}
	if n := snap.DeletedCount(block); n != 3 {
		t.Fatalf("old snapshot count = %d, want 3", n)
	}
	if ok, _ := s.IsDeleted(block, 4); !ok {
		t.Fatal("live view must observe new deletes")
	}

	if _, err := s.Checkpoint(); err != nil {
		t.Fatal(err)
	}
	if n := snap.DeletedCount(block); n != 3 {
		t.Fatalf("snapshot mutated by checkpoint: %d", n)
	}
}

func TestConcurrentDeletesNoResurrection(t *testing.T) {
	s := newTestStore(t, nil)
	const block = "hot-block"
	const workers = 16
	const perWorker = 2000

	var wg sync.WaitGroup
	errCh := make(chan error, workers)
	for w := 0; w < workers; w++ {
		wg.Add(1)
		go func(worker int) {
			defer wg.Done()
			rows := make([]uint32, perWorker)
			for i := range rows {
				rows[i] = uint32((i*workers + worker) % (perWorker * 4))
			}
			if _, err := s.DeleteMany(block, rows); err != nil {
				errCh <- err
			}
		}(w)
	}
	wg.Wait()
	close(errCh)
	for err := range errCh {
		t.Fatalf("concurrent delete: %v", err)
	}

	reopened := reopenStore(t, s)
	want := make(map[uint32]struct{})
	for w := 0; w < workers; w++ {
		for i := 0; i < perWorker; i++ {
			want[uint32((i*workers+w)%(perWorker*4))] = struct{}{}
		}
	}
	for row := range want {
		if ok, _ := reopened.IsDeleted(block, row); !ok {
			t.Fatalf("row %d resurrected after concurrent cycle + reopen", row)
		}
	}
	if n, _ := reopened.DeletedCount(block); n != uint64(len(want)) {
		t.Fatalf("count = %d, want %d", n, len(want))
	}
	if v, _ := reopened.BlockVersion(block); v != workers {
		t.Fatalf("version = %d, want %d (one bump per durable batch)", v, workers)
	}
}

func TestConcurrentDeleteAndCheckpoint(t *testing.T) {
	s := newTestStore(t, nil)
	const block = "compact-block"
	const total = 20000

	stop := make(chan struct{})
	var compactorWG, writerWG sync.WaitGroup

	compactorWG.Add(1)
	go func() {
		defer compactorWG.Done()
		for {
			select {
			case <-stop:
				return
			default:
				if _, err := s.Checkpoint(); err != nil {
					t.Errorf("checkpoint: %v", err)
					return
				}
			}
		}
	}()

	for w := 0; w < 8; w++ {
		writerWG.Add(1)
		go func(worker int) {
			defer writerWG.Done()
			batch := make([]uint32, 0, 256)
			flush := func() {
				if len(batch) == 0 {
					return
				}
				if _, err := s.DeleteMany(block, batch); err != nil {
					t.Errorf("delete: %v", err)
				}
				batch = batch[:0]
			}
			for i := worker; i < total; i += 8 {
				batch = append(batch, uint32(i))
				if len(batch) == 256 {
					flush()
				}
			}
			flush()
		}(w)
	}

	writerWG.Wait()
	close(stop)
	compactorWG.Wait()

	if _, err := s.Checkpoint(); err != nil {
		t.Fatal(err)
	}
	reopened := reopenStore(t, s)
	for row := uint32(0); row < total; row++ {
		if ok, _ := reopened.IsDeleted(block, row); !ok {
			t.Fatalf("row %d resurrected after concurrent checkpoint cycle", row)
		}
	}
	if n, _ := reopened.DeletedCount(block); n != total {
		t.Fatalf("final count = %d, want %d", n, total)
	}
}

func TestDeleteWordsOverlay(t *testing.T) {
	s := newTestStore(t, nil)
	const block = "bm"
	if _, err := s.DeleteWords(block, []uint64{0b1111, 1 << 63}); err != nil {
		t.Fatal(err)
	}
	if _, err := s.DeleteWords(block, []uint64{0b110000}); err != nil {
		t.Fatal(err)
	}
	if n, _ := s.DeletedCount(block); n != 7 {
		t.Fatalf("count = %d, want 7", n)
	}
	if ok, _ := s.IsDeleted(block, 127); !ok {
		t.Fatal("word 1 bit must survive overlay")
	}

	reopened := reopenStore(t, s)
	if n, _ := reopened.DeletedCount(block); n != 7 {
		t.Fatalf("replayed count = %d", n)
	}
}

func TestSequenceMonotonic(t *testing.T) {
	s := newTestStore(t, nil)
	var last uint64
	for i := 0; i < 10; i++ {
		seq, err := s.Delete("x", uint32(i))
		if err != nil {
			t.Fatal(err)
		}
		if seq <= last {
			t.Fatalf("seq not monotonic: %d after %d", seq, last)
		}
		last = seq
	}
	snap, _ := s.Snapshot()
	if snap.Seq() != 10 {
		t.Fatalf("snapshot seq = %d, want 10", snap.Seq())
	}

	seq, err := s.Checkpoint()
	if err != nil || seq != 10 {
		t.Fatalf("checkpoint seq = %d err %v", seq, err)
	}
	next, err := s.Delete("x", 99)
	if err != nil || next != 11 {
		t.Fatalf("post-checkpoint seq = %d err %v", next, err)
	}
}

func TestWALFileLayout(t *testing.T) {
	dir := t.TempDir()
	s, err := Open(dir, nil)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := s.Delete("b", 7); err != nil {
		t.Fatal(err)
	}
	if err := s.Close(); err != nil {
		t.Fatal(err)
	}
	data, err := os.ReadFile(filepath.Join(dir, DefaultWALName))
	if err != nil {
		t.Fatal(err)
	}
	if binary.BigEndian.Uint32(data[:4]) != walMagic {
		t.Fatal("bad WAL magic")
	}
	if binary.BigEndian.Uint32(data[4:8]) != walVersion {
		t.Fatal("bad WAL version")
	}
	if len(data) < walHeaderLen+recHeader+4 {
		t.Fatalf("WAL too short: %d", len(data))
	}
	if got := binary.BigEndian.Uint32(data[walHeaderLen : walHeaderLen+4]); got == 0 {
		t.Fatal("first frame CRC must be non-zero")
	}
}

func TestInvalidArguments(t *testing.T) {
	s := newTestStore(t, nil)
	if _, err := s.Delete("", 1); !errors.Is(err, ErrInvalidArgument) {
		t.Fatalf("empty block id: %v", err)
	}
	if _, err := s.DeleteWords("b", nil); !errors.Is(err, ErrInvalidArgument) {
		t.Fatalf("empty bitmap: %v", err)
	}
	if _, err := Open("", nil); !errors.Is(err, ErrInvalidArgument) {
		t.Fatalf("empty dir: %v", err)
	}
	if err := s.Close(); err != nil {
		t.Fatal(err)
	}
	if _, err := s.Delete("b", 1); !errors.Is(err, ErrStoreClosed) {
		t.Fatalf("closed store: %v", err)
	}
}

func TestRadixSortDedup(t *testing.T) {
	got := sortDedupRows([]uint32{9, 1, 9, 4, 1, 1000000, 4})
	want := []uint32{1, 4, 9, 1000000}
	if len(got) != len(want) {
		t.Fatalf("len = %d, want %v", len(got), want)
	}
	for i := range want {
		if got[i] != want[i] {
			t.Fatalf("got %v want %v", got, want)
		}
	}
	runtime.KeepAlive(got)
}
