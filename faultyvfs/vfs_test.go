package faultyvfs

import (
	"bytes"
	"testing"
)

func TestDirtyBlockVersionsAndFileSync(t *testing.T) {
	v := New(Options{})
	f, err := v.Create("/data")
	if err != nil {
		t.Fatal(err)
	}
	block := make([]byte, v.BlockSize())
	block[0] = 1
	if _, err := f.Write(block); err != nil {
		t.Fatal(err)
	}
	if err := v.SyncDir("/"); err != nil {
		t.Fatal(err)
	}
	info, _ := v.Stat("/data")
	if info.DirtyBlocks != 1 || info.DurableSize != 0 {
		t.Fatalf("before sync: dirty=%d durable=%d", info.DirtyBlocks, info.DurableSize)
	}
	if err := f.Sync(); err != nil {
		t.Fatal(err)
	}
	info, _ = v.Stat("/data")
	if info.DirtyBlocks != 0 || info.DurableSize != int64(v.BlockSize()) {
		t.Fatalf("after sync: dirty=%d durable=%d", info.DirtyBlocks, info.DurableSize)
	}
	// Second write creates a new dirty version while durable view stays put.
	block2 := make([]byte, v.BlockSize())
	block2[0] = 2
	if _, err := f.Seek(0, 0); err != nil {
		t.Fatal(err)
	}
	if _, err := f.Write(block2); err != nil {
		t.Fatal(err)
	}
	report := v.Crash(CrashOptions{Seed: 1})
	clean := report.Images[0]
	if got := clean.Read("/data"); got == nil || got[0] != 1 {
		t.Fatalf("clean image must keep synced bytes, got %v", got)
	}
	full := report.Images[1]
	if got := full.Read("/data"); got == nil || got[0] != 2 {
		t.Fatalf("full image must keep newest bytes, got %v", got)
	}
}

func TestUnsyncedCreateDisappears(t *testing.T) {
	v := New(Options{})
	f, err := v.Create("/ghost")
	if err != nil {
		t.Fatal(err)
	}
	if _, err := f.Write([]byte("hello")); err != nil {
		t.Fatal(err)
	}
	if err := f.Sync(); err != nil {
		t.Fatal(err)
	}
	report := v.Crash(CrashOptions{Seed: 7})
	// Clean image: file synced but parent directory never synced -> vanished.
	if report.Images[0].Exists("/ghost") {
		t.Fatal("clean crash image must drop unsynced directory entry")
	}
	located := report.Locate("/ghost")
	if len(located) == 0 {
		t.Fatal("Locate must point at the unsynced create operation")
	}
	foundCreate := false
	for _, op := range located {
		if op.Kind == OpCreate {
			foundCreate = true
		}
	}
	if !foundCreate {
		t.Fatalf("expected unsynced OpCreate in %+v", located)
	}
	// After SyncDir every image must retain the entry.
	if err := v.SyncDir("/"); err != nil {
		t.Fatal(err)
	}
	report = v.Crash(CrashOptions{Seed: 7})
	for i, img := range report.Images {
		if !img.Exists("/ghost") {
			t.Fatalf("image %d lost synced directory entry", i)
		}
	}
}

func TestUnsyncedRemoveResurrects(t *testing.T) {
	v := New(Options{})
	f, _ := v.Create("/keep")
	_, _ = f.Write([]byte("persisted"))
	_ = f.Sync()
	_ = v.SyncDir("/")
	_ = f.Close()

	if err := v.Remove("/keep"); err != nil {
		t.Fatal(err)
	}
	report := v.Crash(CrashOptions{Seed: 3})
	if !report.Images[0].Exists("/keep") {
		t.Fatal("clean image must resurrect entry whose remove was not dir-synced")
	}
	_ = v.SyncDir("/")
	report = v.Crash(CrashOptions{Seed: 3})
	for _, img := range report.Images {
		if img.Exists("/keep") {
			t.Fatal("synced remove must persist in every image")
		}
	}
}

func TestRenameHalfState(t *testing.T) {
	v := New(Options{})
	f, _ := v.Create("/old")
	_, _ = f.Write([]byte("table-data"))
	_ = f.Sync()
	_ = v.SyncDir("/")
	_ = f.Close()

	if err := v.Rename("/old", "/new"); err != nil {
		t.Fatal(err)
	}
	report := v.Crash(CrashOptions{Seed: 11, ExtraRandom: 8})
	sawOld, sawNew := false, false
	for _, img := range report.Images {
		hasOld := img.Exists("/old")
		hasNew := img.Exists("/new")
		if hasOld {
			sawOld = true
		}
		if hasNew {
			sawNew = true
		}
		if hasOld && hasNew {
			t.Fatal("a single inode must never appear under both names")
		}
	}
	if !sawOld || !sawNew {
		t.Fatalf("expected both rename outcomes across images, old=%v new=%v", sawOld, sawNew)
	}
	_ = v.SyncDir("/")
	report = v.Crash(CrashOptions{Seed: 11})
	for _, img := range report.Images {
		if img.Exists("/old") || !img.Exists("/new") {
			t.Fatal("synced rename must be stable in every image")
		}
	}
}

func TestTornAndReorderImages(t *testing.T) {
	v := New(Options{})
	f, _ := v.Create("/blk")
	_ = v.SyncDir("/")
	first := bytes.Repeat([]byte{0xA}, v.BlockSize())
	second := bytes.Repeat([]byte{0xB}, v.BlockSize())
	_, _ = f.Write(first)
	_ = f.Sync()
	// Rewrite the same block so only block 0 carries dirty versions.
	if _, err := f.Seek(0, 0); err != nil {
		t.Fatal(err)
	}
	_, _ = f.Write(second)

	report := v.Crash(CrashOptions{Seed: 5})
	torn := report.Images[3]
	if torn.Mode != ModeTorn {
		t.Fatalf("index 3 should be torn mode, got %s", torn.Mode)
	}
	data := torn.Read("/blk")
	fates := torn.FileBlocks["/blk"]
	if len(fates) != 1 || fates[0].Fate != FateTorn || fates[0].TornSector < 0 {
		t.Fatalf("expected one torn block, got %+v", fates)
	}
	// Prefix of torn block carries new bytes; suffix is zero.
	if data[0] != 0xB || data[v.BlockSize()-1] != 0 {
		t.Fatalf("torn block must split new bytes and zero tail, got %x/%x", data[0], data[len(data)-1])
	}

	oldTorn := report.Images[4]
	data = oldTorn.Read("/blk")
	if data[v.BlockSize()-1] != 0xA {
		t.Fatalf("torn-old must retain prior bytes past tear, got %x", data[len(data)-1])
	}

	// Across many randomized images, reorder must eventually expose the old
	// version while the newer write is lost.
	report = v.Crash(CrashOptions{Seed: 9, ExtraRandom: 64})
	sawOldVersion := false
	for _, img := range report.Images {
		if data := img.Read("/blk"); data != nil && len(data) > 0 && data[0] == 0xA {
			sawOldVersion = true
		}
		for _, bf := range img.FileBlocks["/blk"] {
			if bf.Fate == FateOldVersion {
				sawOldVersion = true
			}
		}
	}
	if !sawOldVersion {
		t.Fatal("randomized images never produced an out-of-order old version")
	}
}

func TestOpenHandleTracking(t *testing.T) {
	v := New(Options{})
	f1, _ := v.Create("/a")
	f2, _ := v.OpenFile("/b", O_CREATE|O_RDONLY)
	if len(v.OpenHandles()) != 2 {
		t.Fatalf("want 2 open handles, got %d", len(v.OpenHandles()))
	}
	_ = f1.Close()
	if len(v.OpenHandles()) != 1 {
		t.Fatalf("want 1 handle after close, got %d", len(v.OpenHandles()))
	}
	if err := f2.Close(); err != nil {
		t.Fatal(err)
	}
	if len(v.OpenHandles()) != 0 {
		t.Fatal("all handles must be released")
	}
}

func TestSparseImageReadAtAndSize(t *testing.T) {
	v := New(Options{})
	f, _ := v.Create("/sparse")
	_ = v.SyncDir("/")
	// Write blocks 0 and 2, leaving block 1 as a hole.
	block0 := make([]byte, v.BlockSize())
	block0[0] = 0x11
	if _, err := f.Write(block0); err != nil {
		t.Fatal(err)
	}
	if _, err := f.Seek(int64(v.BlockSize())*2, 0); err != nil {
		t.Fatal(err)
	}
	block2 := make([]byte, v.BlockSize())
	block2[0] = 0x22
	if _, err := f.Write(block2); err != nil {
		t.Fatal(err)
	}
	full := v.Crash(CrashOptions{Seed: 1}).Images[1]
	size, ok := full.Size("/sparse")
	if !ok || size != int64(v.BlockSize())*3 {
		t.Fatalf("size=%d ok=%v", size, ok)
	}
	// ReadAt into the hole must yield zeros without materializing the file.
	dst := make([]byte, 4)
	n := full.ReadAt("/sparse", dst, int64(v.BlockSize()))
	if n != 4 || dst[0] != 0 {
		t.Fatalf("hole read n=%d bytes=%v", n, dst)
	}
	// ReadAt at block 2 returns the written marker.
	dst2 := make([]byte, 1)
	if full.ReadAt("/sparse", dst2, int64(v.BlockSize())*2); dst2[0] != 0x22 {
		t.Fatalf("block2 marker=%x", dst2[0])
	}
	// After Read, the contiguous view is cached and length-consistent.
	all := full.Read("/sparse")
	if int64(len(all)) != size || all[0] != 0x11 || all[2*v.BlockSize()] != 0x22 {
		t.Fatal("materialized view mismatch")
	}
}
