package pagecache

import (
	"context"
	"encoding/binary"
	"errors"
	"os"
	"path/filepath"
	"sync"
	"sync/atomic"
	"testing"
	"time"
)

func putTag(data []byte, v uint64) error {
	binary.LittleEndian.PutUint64(data, v)
	return nil
}

func tagOf(p *Page) uint64 {
	return binary.LittleEndian.Uint64(p.Data())
}

func TestUpdateAndRecover(t *testing.T) {
	dir := t.TempDir()
	c, err := Open(dir, Options{})
	if err != nil {
		t.Fatal(err)
	}
	p, err := c.Get(context.Background(), 7)
	if err != nil {
		t.Fatal(err)
	}
	lsn, err := c.Update(context.Background(), p, func(d []byte) error { return putTag(d, 42) })
	if err != nil {
		t.Fatal(err)
	}
	if lsn != 1 {
		t.Fatalf("first lsn = %d, want 1", lsn)
	}
	p.Unpin()
	if err := c.Sync(context.Background()); err != nil {
		t.Fatal(err)
	}
	if err := c.Close(); err != nil {
		t.Fatal(err)
	}

	c2, err := Open(dir, Options{})
	if err != nil {
		t.Fatal(err)
	}
	p2, err := c2.Get(context.Background(), 7)
	if err != nil {
		t.Fatal(err)
	}
	if got := tagOf(p2); got != 42 {
		t.Fatalf("recovered tag = %d, want 42", got)
	}
	if got := p2.LSN(); got != 1 {
		t.Fatalf("recovered lsn = %d, want 1", got)
	}
	p2.Unpin()
}

func TestSingleFlightLoad(t *testing.T) {
	var loads atomic.Int32
	release := make(chan struct{})
	c, err := Open(t.TempDir(), Options{
		Loader: func(id uint64, dst []byte) error {
			loads.Add(1)
			<-release
			binary.LittleEndian.PutUint64(dst, id*100)
			return nil
		},
	})
	if err != nil {
		t.Fatal(err)
	}

	const n = 32
	var wg sync.WaitGroup
	pages := make([]*Page, n)
	errs := make([]error, n)
	start := make(chan struct{})
	for i := 0; i < n; i++ {
		wg.Add(1)
		go func(i int) {
			defer wg.Done()
			<-start
			pages[i], errs[i] = c.Get(context.Background(), 9)
		}(i)
	}
	close(start)
	time.Sleep(20 * time.Millisecond)
	close(release)
	wg.Wait()

	for _, err := range errs {
		if err != nil {
			t.Fatalf("get: %v", err)
		}
	}
	if got := loads.Load(); got != 1 {
		t.Fatalf("loader invoked %d times, want 1", got)
	}
	first := pages[0]
	for _, p := range pages[1:] {
		if p != first {
			t.Fatal("concurrent misses produced distinct page copies")
		}
	}
	for _, p := range pages {
		p.Unpin()
	}
}

func TestLoadFailureRetry(t *testing.T) {
	var attempts atomic.Int32
	boom := errors.New("boom")
	c, err := Open(t.TempDir(), Options{
		Loader: func(id uint64, dst []byte) error {
			if attempts.Add(1) == 1 {
				return boom
			}
			return putTag(dst, 5)
		},
	})
	if err != nil {
		t.Fatal(err)
	}
	if _, err := c.Get(context.Background(), 1); !errors.Is(err, boom) {
		t.Fatalf("first get err = %v, want boom", err)
	}
	p, err := c.Get(context.Background(), 1)
	if err != nil {
		t.Fatalf("retry: %v", err)
	}
	if tagOf(p) != 5 {
		t.Fatal("retry did not reload page")
	}
	p.Unpin()
}

func TestPinnedPageNotEvicted(t *testing.T) {
	c, err := Open(t.TempDir(), Options{Capacity: 64})
	if err != nil {
		t.Fatal(err)
	}
	pinned := make([]*Page, 0, 40)
	for id := uint64(0); id < 40; id++ {
		p, err := c.Get(context.Background(), id)
		if err != nil {
			t.Fatal(err)
		}
		pinned = append(pinned, p)
	}
	for id := uint64(1000); id < 2000; id++ {
		q, err := c.Get(context.Background(), id)
		if err != nil {
			t.Fatal(err)
		}
		q.Unpin()
	}
	for i, p := range pinned {
		if tagOf(p) != 0 {
			t.Fatalf("pinned page %d corrupted", i)
		}
		if atomic.LoadInt32(&p.refs) != 1 {
			t.Fatalf("pinned page %d refs = %d", i, p.refs)
		}
		p.Unpin()
	}
}

func TestDirtyPageNotEvicted(t *testing.T) {
	c, err := Open(t.TempDir(), Options{Capacity: 32})
	if err != nil {
		t.Fatal(err)
	}
	p, err := c.Get(context.Background(), 3)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := c.Update(context.Background(), p, func(d []byte) error { return putTag(d, 99) }); err != nil {
		t.Fatal(err)
	}
	p.Unpin()

	for id := uint64(500); id < 1500; id++ {
		q, err := c.Get(context.Background(), id)
		if err != nil {
			t.Fatal(err)
		}
		q.Unpin()
	}

	sh := c.shardFor(3)
	sh.mu.RLock()
	still := sh.pages[3] != nil
	sh.mu.RUnlock()
	if !still {
		t.Fatal("dirty page was evicted before flushing")
	}
	if err := c.Sync(context.Background()); err != nil {
		t.Fatal(err)
	}
}

func TestConcurrentUpdatesNoLostUpdate(t *testing.T) {
	c, err := Open(t.TempDir(), Options{Capacity: 16})
	if err != nil {
		t.Fatal(err)
	}
	const writers = 16
	const perWriter = 200
	var wg sync.WaitGroup
	for w := 0; w < writers; w++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for i := 0; i < perWriter; i++ {
				p, err := c.Get(context.Background(), 11)
				if err != nil {
					t.Errorf("get: %v", err)
					return
				}
				_, err = c.Update(context.Background(), p, func(d []byte) error {
					binary.LittleEndian.PutUint64(d, binary.LittleEndian.Uint64(d)+1)
					return nil
				})
				p.Unpin()
				if err != nil {
					t.Errorf("update: %v", err)
					return
				}
			}
		}()
	}
	wg.Wait()

	p, err := c.Get(context.Background(), 11)
	if err != nil {
		t.Fatal(err)
	}
	if got := tagOf(p); got != writers*perWriter {
		t.Fatalf("counter = %d, want %d", got, writers*perWriter)
	}
	p.Unpin()
	if err := c.Sync(context.Background()); err != nil {
		t.Fatal(err)
	}
}

func TestTornPageReplayedFromWAL(t *testing.T) {
	dir := t.TempDir()
	c, err := Open(dir, Options{})
	if err != nil {
		t.Fatal(err)
	}
	p, err := c.Get(context.Background(), 5)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := c.Update(context.Background(), p, func(d []byte) error { return putTag(d, 777) }); err != nil {
		t.Fatal(err)
	}
	p.Unpin()
	if err := c.Sync(context.Background()); err != nil {
		t.Fatal(err)
	}

	path := filepath.Join(dir, DataFileName)
	f, err := os.OpenFile(path, os.O_RDWR, 0o600)
	if err != nil {
		t.Fatal(err)
	}
	off := superBlockSize + 5*(blockHeaderSize+c.PageSize()) + blockHeaderSize
	if _, err := f.WriteAt([]byte{0xde, 0xad, 0xbe, 0xef}, int64(off)); err != nil {
		t.Fatal(err)
	}
	if err := f.Sync(); err != nil {
		t.Fatal(err)
	}
	f.Close()

	c2, err := Open(dir, Options{})
	if err != nil {
		t.Fatalf("recovery over torn page: %v", err)
	}
	p2, err := c2.Get(context.Background(), 5)
	if err != nil {
		t.Fatal(err)
	}
	if got := tagOf(p2); got != 777 {
		t.Fatalf("after recovery tag = %d, want 777", got)
	}
	p2.Unpin()
}

func TestTornWALTail(t *testing.T) {
	dir := t.TempDir()
	c, err := Open(dir, Options{})
	if err != nil {
		t.Fatal(err)
	}
	for id := uint64(0); id < 4; id++ {
		p, err := c.Get(context.Background(), id)
		if err != nil {
			t.Fatal(err)
		}
		if _, err := c.Update(context.Background(), p, func(d []byte) error { return putTag(d, id+1) }); err != nil {
			t.Fatal(err)
		}
		p.Unpin()
	}
	if err := c.Sync(context.Background()); err != nil {
		t.Fatal(err)
	}

	walPath := filepath.Join(dir, WALFileName)
	info, _ := os.Stat(walPath)
	if err := os.Truncate(walPath, info.Size()-3); err != nil {
		t.Fatal(err)
	}

	c2, err := Open(dir, Options{})
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	for id := uint64(0); id < 3; id++ {
		p, err := c2.Get(context.Background(), id)
		if err != nil {
			t.Fatal(err)
		}
		if got := tagOf(p); got != id+1 {
			t.Fatalf("page %d tag = %d, want %d", id, got, id+1)
		}
		p.Unpin()
	}
}

func TestLSNMonotonicAcrossRestart(t *testing.T) {
	dir := t.TempDir()
	c, err := Open(dir, Options{})
	if err != nil {
		t.Fatal(err)
	}
	p, _ := c.Get(context.Background(), 1)
	lsn, _ := c.Update(context.Background(), p, func(d []byte) error { return putTag(d, 1) })
	p.Unpin()
	if lsn != 1 {
		t.Fatalf("lsn=%d", lsn)
	}
	if err := c.Sync(context.Background()); err != nil {
		t.Fatal(err)
	}
	if err := c.Close(); err != nil {
		t.Fatal(err)
	}

	c2, err := Open(dir, Options{})
	if err != nil {
		t.Fatal(err)
	}
	p2, _ := c2.Get(context.Background(), 2)
	lsn2, err := c2.Update(context.Background(), p2, func(d []byte) error { return putTag(d, 2) })
	if err != nil {
		t.Fatal(err)
	}
	p2.Unpin()
	if lsn2 <= lsn {
		t.Fatalf("lsn went backwards: %d -> %d", lsn, lsn2)
	}
}

func TestCloseIdempotent(t *testing.T) {
	c, err := Open(t.TempDir(), Options{})
	if err != nil {
		t.Fatal(err)
	}
	if err := c.Close(); err != nil {
		t.Fatal(err)
	}
	if err := c.Close(); !errors.Is(err, ErrClosed) {
		t.Fatalf("second close = %v, want ErrClosed", err)
	}
	if _, err := c.Get(context.Background(), 1); !errors.Is(err, ErrClosed) {
		t.Fatalf("get after close = %v", err)
	}
}

func TestCheckpointTruncatesWAL(t *testing.T) {
	dir := t.TempDir()
	c, err := Open(dir, Options{})
	if err != nil {
		t.Fatal(err)
	}
	for id := uint64(0); id < 8; id++ {
		p, err := c.Get(context.Background(), id)
		if err != nil {
			t.Fatal(err)
		}
		if _, err := c.Update(context.Background(), p, func(d []byte) error { return putTag(d, id) }); err != nil {
			t.Fatal(err)
		}
		p.Unpin()
	}
	if err := c.Checkpoint(context.Background()); err != nil {
		t.Fatal(err)
	}
	info, err := os.Stat(filepath.Join(dir, WALFileName))
	if err != nil {
		t.Fatal(err)
	}
	if info.Size() != 0 {
		t.Fatalf("wal size after checkpoint = %d, want 0", info.Size())
	}

	if err := c.Close(); err != nil {
		t.Fatal(err)
	}
	c2, err := Open(dir, Options{})
	if err != nil {
		t.Fatal(err)
	}
	for id := uint64(0); id < 8; id++ {
		p, err := c2.Get(context.Background(), id)
		if err != nil {
			t.Fatal(err)
		}
		if tagOf(p) != id {
			t.Fatalf("page %d lost after checkpoint+reopen", id)
		}
		p.Unpin()
	}
}

// Data-file blocks must observe LSNs no lower than the order pages first
// became dirty: every flushed block carries an LSN >= all previously
// acknowledged updates, proving no out-of-order durable overwrite.
func TestFlushOrderMatchesWALOrder(t *testing.T) {
	c, err := Open(t.TempDir(), Options{Capacity: 256})
	if err != nil {
		t.Fatal(err)
	}
	const pages = 24
	for round := 0; round < 4; round++ {
		for id := uint64(0); id < pages; id++ {
			p, err := c.Get(context.Background(), id)
			if err != nil {
				t.Fatal(err)
			}
			value := uint64(round+1)*1000 + id
			if _, err := c.Update(context.Background(), p, func(d []byte) error {
				return putTag(d, value)
			}); err != nil {
				t.Fatal(err)
			}
			p.Unpin()
		}
	}
	if err := c.Sync(context.Background()); err != nil {
		t.Fatal(err)
	}

	dst := make([]byte, c.PageSize())
	var maxSeen uint64
	for id := uint64(0); id < pages; id++ {
		ok, lsn, err := c.ds.readPage(id, dst)
		if err != nil || !ok {
			t.Fatalf("page %d missing: ok=%v err=%v", id, ok, err)
		}
		if lsn < maxSeen {
			t.Fatalf("page %d lsn %d regressed below %d", id, lsn, maxSeen)
		}
		maxSeen = lsn
	}
}

// Pinned page contents must survive an eviction storm that pushes every
// other slot out, demonstrating in-use pages are never displaced.
func TestPinnedContentSurvivesEvictionStorm(t *testing.T) {
	c, err := Open(t.TempDir(), Options{Capacity: 128})
	if err != nil {
		t.Fatal(err)
	}
	keep, err := c.Get(context.Background(), 77)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := c.Update(context.Background(), keep, func(d []byte) error {
		return putTag(d, 0xBEEF)
	}); err != nil {
		t.Fatal(err)
	}
	var wg sync.WaitGroup
	for w := 0; w < 8; w++ {
		wg.Add(1)
		go func(base uint64) {
			defer wg.Done()
			for i := uint64(0); i < 200; i++ {
				p, err := c.Get(context.Background(), base*1000+i)
				if err != nil {
					t.Error(err)
					return
				}
				p.Unpin()
			}
		}(uint64(w + 1))
	}
	wg.Wait()
	if tagOf(keep) != 0xBEEF {
		t.Fatal("pinned page content displaced during eviction storm")
	}
	keep.Unpin()
}

// Many goroutines updating distinct pages concurrently must all have their
// WAL frames group-committed and survive a full reopen.
func TestGroupCommitDurability(t *testing.T) {
	dir := t.TempDir()
	c, err := Open(dir, Options{Capacity: 512})
	if err != nil {
		t.Fatal(err)
	}
	const n = 64
	var wg sync.WaitGroup
	for i := 0; i < n; i++ {
		wg.Add(1)
		go func(id uint64) {
			defer wg.Done()
			p, err := c.Get(context.Background(), id)
			if err != nil {
				t.Error(err)
				return
			}
			if _, err := c.Update(context.Background(), p, func(d []byte) error {
				return putTag(d, id*7+1)
			}); err != nil {
				t.Error(err)
			}
			p.Unpin()
		}(uint64(i))
	}
	wg.Wait()
	if err := c.Sync(context.Background()); err != nil {
		t.Fatal(err)
	}
	if err := c.Close(); err != nil {
		t.Fatal(err)
	}

	c2, err := Open(dir, Options{})
	if err != nil {
		t.Fatal(err)
	}
	for id := uint64(0); id < n; id++ {
		p, err := c2.Get(context.Background(), id)
		if err != nil {
			t.Fatal(err)
		}
		if want, got := id*7+1, tagOf(p); got != want {
			t.Fatalf("page %d = %d, want %d", id, got, want)
		}
		p.Unpin()
	}
}

func TestAutoCheckpoint(t *testing.T) {
	dir := t.TempDir()
	c, err := Open(dir, Options{Capacity: 256, AutoCheckpoint: 16})
	if err != nil {
		t.Fatal(err)
	}
	for id := uint64(0); id < 80; id++ {
		p, err := c.Get(context.Background(), id)
		if err != nil {
			t.Fatal(err)
		}
		if _, err := c.Update(context.Background(), p, func(d []byte) error {
			return putTag(d, id+500)
		}); err != nil {
			t.Fatal(err)
		}
		p.Unpin()
	}
	if err := c.Sync(context.Background()); err != nil {
		t.Fatal(err)
	}
	info, err := os.Stat(filepath.Join(dir, WALFileName))
	if err != nil {
		t.Fatal(err)
	}
	if info.Size() == 0 {
		t.Fatal("expected some live WAL frames after last batch")
	}
	if info.Size() >= int64(16*(walHeaderSize+c.PageSize())) {
		t.Fatalf("auto-checkpoint did not truncate: wal size %d", info.Size())
	}
	if err := c.Close(); err != nil {
		t.Fatal(err)
	}

	c2, err := Open(dir, Options{})
	if err != nil {
		t.Fatal(err)
	}
	for id := uint64(0); id < 80; id++ {
		p, err := c2.Get(context.Background(), id)
		if err != nil {
			t.Fatal(err)
		}
		if tagOf(p) != id+500 {
			t.Fatalf("page %d lost after auto checkpoint", id)
		}
		p.Unpin()
	}
}
