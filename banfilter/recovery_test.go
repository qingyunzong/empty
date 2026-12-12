package banfilter

import (
	"encoding/binary"
	"errors"
	"fmt"
	"hash/crc32"
	"os"
	"path/filepath"
	"testing"
	"time"
)

func TestTornTailIsTruncated(t *testing.T) {
	clk := &fakeClock{t: time.Unix(1000, 0)}
	dir := filepath.Join(t.TempDir(), "store")

	f, err := Open(dir, testOpts(clk)...)
	if err != nil {
		t.Fatal(err)
	}
	if err := f.Ban("good", time.Hour); err != nil {
		t.Fatal(err)
	}
	if err := f.Sync(); err != nil {
		t.Fatal(err)
	}
	walPath := filepath.Join(dir, walName)
	info, err := os.Stat(walPath)
	if err != nil {
		t.Fatal(err)
	}
	goodSize := info.Size()

	// A length prefix claiming 50 bytes but only 12 present: exactly the
	// signature of power loss mid-write.
	torn := make([]byte, 12)
	binary.LittleEndian.PutUint32(torn, 50)
	torn[4] = magic0
	if err := f.Close(); err != nil {
		t.Fatal(err)
	}
	hf, err := os.OpenFile(walPath, os.O_WRONLY|os.O_APPEND, 0o644)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := hf.Write(torn); err != nil {
		t.Fatal(err)
	}
	hf.Close()

	g := reopen(t, dir, clk)
	defer g.Close()
	if !g.IsBanned("good") {
		t.Fatal("valid prefix must replay")
	}
	if g.Len() != 1 {
		t.Fatalf("Len = %d, want 1", g.Len())
	}

	info, _ = os.Stat(walPath)
	if info.Size() != goodSize {
		t.Fatalf("WAL size = %d after truncation, want %d", info.Size(), goodSize)
	}

	// Appends after recovery must remain readable.
	if err := g.Ban("after", time.Hour); err != nil {
		t.Fatal(err)
	}
	if err := g.Sync(); err != nil {
		t.Fatal(err)
	}
	h := reopen(t, dir, clk)
	defer h.Close()
	if !h.IsBanned("after") || !h.IsBanned("good") {
		t.Fatal("post-recovery writes must persist")
	}
}

func buildFrame(t *testing.T, frameType byte, key string, untilNanos int64) []byte {
	t.Helper()
	payloadLen := len(key)
	if frameType == frameBan {
		payloadLen += 8
	}
	frameLen := headerLen + payloadLen + crcLen
	buf := make([]byte, sizePrefix+frameLen)
	binary.LittleEndian.PutUint32(buf, uint32(frameLen))
	buf[sizePrefix] = magic0
	buf[sizePrefix+1] = magic1
	buf[sizePrefix+2] = frameType
	binary.LittleEndian.PutUint32(buf[sizePrefix+3:], uint32(len(key)))
	off := sizePrefix + headerLen
	if frameType == frameBan {
		binary.LittleEndian.PutUint64(buf[off:], uint64(untilNanos))
		off += 8
	}
	copy(buf[off:], key)
	sum := crc32.Checksum(buf[sizePrefix:sizePrefix+headerLen+payloadLen], castagnoli)
	binary.LittleEndian.PutUint32(buf[sizePrefix+frameLen-crcLen:], sum)
	return buf
}

func TestCorruptFrameRejected(t *testing.T) {
	clk := &fakeClock{t: time.Unix(1000, 0)}
	dir := filepath.Join(t.TempDir(), "store")

	f, err := Open(dir, testOpts(clk)...)
	if err != nil {
		t.Fatal(err)
	}
	if err := f.Ban("good", time.Hour); err != nil {
		t.Fatal(err)
	}
	if err := f.Sync(); err != nil {
		t.Fatal(err)
	}

	// Complete frame with a flipped payload byte so the CRC fails.
	bad := buildFrame(t, frameBan, "evil", 999)
	bad[len(bad)-1] ^= 0xFF
	if err := f.Close(); err != nil {
		t.Fatal(err)
	}
	hf, err := os.OpenFile(filepath.Join(dir, walName), os.O_WRONLY|os.O_APPEND, 0o644)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := hf.Write(bad); err != nil {
		t.Fatal(err)
	}
	hf.Close()

	if _, err := Open(dir, testOpts(clk)...); !errors.Is(err, ErrCorrupt) {
		t.Fatalf("want ErrCorrupt, got %v", err)
	}
}

func TestExpiredBanNotResurrected(t *testing.T) {
	clk := &fakeClock{t: time.Unix(1000, 0)}
	dir := filepath.Join(t.TempDir(), "store")

	f, err := Open(dir, testOpts(clk)...)
	if err != nil {
		t.Fatal(err)
	}
	if err := f.Ban("old", 10*time.Second); err != nil {
		t.Fatal(err)
	}
	if err := f.Ban("keep", time.Hour); err != nil {
		t.Fatal(err)
	}
	if err := f.Sync(); err != nil {
		t.Fatal(err)
	}
	f.Close()

	// Restart after the short ban has already expired.
	clk.advance(30 * time.Second)
	g := reopen(t, dir, clk)
	defer g.Close()
	if g.IsBanned("old") {
		t.Fatal("expired ban must be dropped during replay")
	}
	if !g.IsBanned("keep") {
		t.Fatal("unexpired ban must survive")
	}
}

func TestCompaction(t *testing.T) {
	clk := &fakeClock{t: time.Unix(1000, 0)}
	f, dir := newTestFilter(t, clk)

	for i := 0; i < 100; i++ {
		if err := f.Ban(fmt.Sprintf("k%d", i), time.Hour); err != nil {
			t.Fatal(err)
		}
	}
	if err := f.Unban("k0"); err != nil {
		t.Fatal(err)
	}
	if err := f.Ban("expiring", 10*time.Second); err != nil {
		t.Fatal(err)
	}
	if err := f.Sync(); err != nil {
		t.Fatal(err)
	}
	walBefore := f.wal.size()

	clk.advance(20 * time.Second)
	if err := f.Compact(); err != nil {
		t.Fatal(err)
	}
	if f.wal.size() != 0 {
		t.Fatalf("WAL after compact = %d, want 0", f.wal.size())
	}
	if f.wal.snapshotSize() == 0 {
		t.Fatal("snapshot must exist after compaction")
	}
	if f.wal.snapshotSize() >= walBefore {
		t.Fatal("snapshot should be smaller than the full WAL")
	}

	f.Close()
	g := reopen(t, dir, clk)
	defer g.Close()
	if g.IsBanned("k0") {
		t.Fatal("unbanned key must not return from snapshot")
	}
	if g.IsBanned("expiring") {
		t.Fatal("expired key must not return from snapshot")
	}
	if g.Len() != 99 {
		t.Fatalf("snapshot Len = %d, want 99", g.Len())
	}

	// The log must keep accepting writes post-compaction.
	if err := g.Ban("fresh", time.Hour); err != nil {
		t.Fatal(err)
	}
	if err := g.Sync(); err != nil {
		t.Fatal(err)
	}
	h := reopen(t, dir, clk)
	defer h.Close()
	if !h.IsBanned("fresh") || !h.IsBanned("k50") {
		t.Fatal("state across compacted log must be complete")
	}
}
