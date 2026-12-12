package segmentdir

import (
	"errors"
	"os"
	"path/filepath"
	"sync/atomic"
	"testing"
)

func TestReclaimFailureRetries(t *testing.T) {
	dir := filepath.Join(t.TempDir(), "seg")
	var fail atomic.Bool
	fail.Store(true)
	d, err := Open(dir, Config{
		SyncAlways: true,
		Reclaim: func(file string) error {
			if fail.Load() {
				return errors.New("disk busy")
			}
			return defaultReclaim(dir)(file)
		},
	})
	if err != nil {
		t.Fatal(err)
	}
	defer d.Close()

	s, _ := d.Register(NewSegment{File: "a", MinKey: []byte("a"), MaxKey: []byte("z")})
	d.WriteSegmentFile("a", []byte("payload"))
	if _, err := d.Commit(
		[]NewSegment{{File: "b", MinKey: []byte("a"), MaxKey: []byte("z")}},
		[]uint64{s.ID},
	); err != nil {
		t.Fatal(err)
	}

	d.waitForReclaim()
	// Reclaim failed: the file must remain and the entry stay obsolete.
	if _, err := os.Stat(filepath.Join(dir, "a")); err != nil {
		t.Fatalf("file removed despite reclaim failure: %v", err)
	}
	e := d.entries[s.ID]
	if e == nil || e.state.Load() != uint32(stateObsolete) {
		t.Fatalf("entry not retained for retry: %+v", e)
	}

	// Once the reclaimer succeeds, the queued segment is deleted.
	fail.Store(false)
	d.waitForReclaim()
	if _, err := os.Stat(filepath.Join(dir, "a")); !os.IsNotExist(err) {
		t.Fatalf("segment not reclaimed after recovery, err=%v", err)
	}
	if _, ok := d.entries[s.ID]; ok {
		t.Fatal("reclaimed entry still in map")
	}
}
