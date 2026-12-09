package wal

import (
	"bytes"
	"errors"
	"os"
	"path/filepath"
	"testing"
)

func openTestLog(t *testing.T) *Log {
	t.Helper()
	lg, err := Open(Options{Path: filepath.Join(t.TempDir(), "wal.log")})
	if err != nil {
		t.Fatalf("Open: %v", err)
	}
	t.Cleanup(func() { _ = lg.Close() })
	return lg
}

func TestEncodeDecodeFrameRoundTrip(t *testing.T) {
	rec := &Record{Seq: 42, Type: TypeCommit, ID: "req-中文-1", Payload: bytes.Repeat([]byte("p"), 1000), Ts: 7}
	frame, err := EncodeFrame(rec)
	if err != nil {
		t.Fatal(err)
	}
	decoded, end, err := decodeFrame(bytes.NewReader(frame), 0, DefaultMaxFrameBytes)
	if err != nil {
		t.Fatalf("decode: %v", err)
	}
	if decoded.Seq != 42 || decoded.ID != rec.ID || decoded.Ts != 7 {
		t.Fatalf("decoded header mismatch: %+v", decoded)
	}
	if !bytes.Equal(decoded.Payload, rec.Payload) {
		t.Fatal("payload mismatch")
	}
	if end != int64(len(frame)) {
		t.Fatalf("end=%d frameLen=%d", end, len(frame))
	}
}

func TestAppendBatchAssignsSeqAndReplay(t *testing.T) {
	lg := openTestLog(t)
	recs := []Record{
		{ID: "a", Payload: []byte("va"), Ts: 1},
		{ID: "b", Payload: []byte("vb"), Ts: 2},
		{ID: "c", Payload: []byte("vc"), Ts: 3},
	}
	results, err := lg.AppendBatch(recs)
	if err != nil {
		t.Fatalf("AppendBatch: %v", err)
	}
	if len(results) != 3 || results[0].Seq != 1 || results[2].Seq != 3 {
		t.Fatalf("results = %+v", results)
	}
	if results[0].Offset != 0 || results[1].Offset <= results[0].Offset {
		t.Fatalf("offsets not ordered: %+v", results)
	}
	if results[0].EndOffset != results[1].Offset {
		t.Fatal("frames must be contiguous")
	}

	replay, err := lg.Replay()
	if err != nil {
		t.Fatal(err)
	}
	if replay.Torn || len(replay.Records) != 3 {
		t.Fatalf("replay = %+v", replay)
	}
	for i, got := range replay.Records {
		if got.ID != recs[i].ID || got.Seq != uint64(i+1) {
			t.Fatalf("record %d mismatch: %+v", i, got)
		}
		if got.Offset != results[i].Offset || got.EndOffset != results[i].EndOffset {
			t.Fatalf("offset metadata mismatch for %d", i)
		}
	}
}

func TestReplayTornTailIsTruncatable(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, "wal.log")
	lg, err := Open(Options{Path: path})
	if err != nil {
		t.Fatal(err)
	}
	if _, err := lg.AppendBatch([]Record{{ID: "good-1", Payload: []byte("x")}, {ID: "good-2", Payload: []byte("y")}}); err != nil {
		t.Fatal(err)
	}
	goodEnd := lg.Size()
	if err := lg.Close(); err != nil {
		t.Fatal(err)
	}

	// Simulate power loss mid-write: append half of a valid frame.
	torn, err := EncodeFrame(&Record{Seq: 3, ID: "torn-request", Payload: []byte("partial"), Ts: 9})
	if err != nil {
		t.Fatal(err)
	}
	f, err := os.OpenFile(path, os.O_WRONLY|os.O_APPEND, 0o644)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := f.Write(torn[:len(torn)/2]); err != nil {
		t.Fatal(err)
	}
	if err := f.Close(); err != nil {
		t.Fatal(err)
	}

	lg2, err := Open(Options{Path: path})
	if err != nil {
		t.Fatal(err)
	}
	defer lg2.Close()
	replay, err := lg2.Replay()
	if err != nil {
		t.Fatal(err)
	}
	if !replay.Torn {
		t.Fatal("expected torn tail")
	}
	if len(replay.Records) != 2 || replay.ValidEnd != goodEnd {
		t.Fatalf("validEnd=%d goodEnd=%d records=%d", replay.ValidEnd, goodEnd, len(replay.Records))
	}
	if replay.Size != goodEnd+int64(len(torn)/2) {
		t.Fatalf("size=%d", replay.Size)
	}
	if err := lg2.Truncate(replay.ValidEnd); err != nil {
		t.Fatalf("truncate: %v", err)
	}
	replay2, err := lg2.Replay()
	if err != nil {
		t.Fatal(err)
	}
	if replay2.Torn || len(replay2.Records) != 2 || replay2.ValidEnd != goodEnd {
		t.Fatalf("post-truncate replay = %+v", replay2)
	}

	// A new record appends cleanly after truncation and gets seq 3.
	res, err := lg2.AppendBatch([]Record{{ID: "recovered-3", Payload: []byte("z")}})
	if err != nil {
		t.Fatal(err)
	}
	if res[0].Seq != 3 {
		t.Fatalf("seq after recovery = %d, want 3", res[0].Seq)
	}
}

func TestReplayBadCRCStops(t *testing.T) {
	path := filepath.Join(t.TempDir(), "wal.log")
	lg, err := Open(Options{Path: path})
	if err != nil {
		t.Fatal(err)
	}
	if _, err := lg.AppendBatch([]Record{{ID: "ok", Payload: []byte("a")}}); err != nil {
		t.Fatal(err)
	}
	end := lg.Size()
	bad, err := EncodeFrame(&Record{Seq: 2, ID: "bad", Payload: []byte("b")})
	if err != nil {
		t.Fatal(err)
	}
	bad[35] ^= 0xFF // flip the payload byte (header=32, id="bad" occupies 32..34)
	// Append the corrupted frame directly through the file to bypass CRC.
	if err := lg.Close(); err != nil {
		t.Fatal(err)
	}
	f, err := os.OpenFile(path, os.O_WRONLY|os.O_APPEND, 0o644)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := f.Write(bad); err != nil {
		t.Fatal(err)
	}
	f.Close()

	records, scanErr := ScanFile(path)
	if scanErr == nil {
		t.Fatal("ScanFile should report the corrupt frame")
	}
	if len(records) != 1 || records[0].ID != "ok" {
		t.Fatalf("ScanFile should return valid prefix plus error, got %+v", records)
	}

	lg2, err := Open(Options{Path: path})
	if err != nil {
		t.Fatal(err)
	}
	defer lg2.Close()
	replay, err := lg2.Replay()
	if err != nil {
		t.Fatal(err)
	}
	if !replay.Torn || replay.ValidEnd != end {
		t.Fatalf("expected CRC stop at %d, got %+v", end, replay)
	}
}

func TestScanFileMissing(t *testing.T) {
	if _, err := ScanFile(filepath.Join(t.TempDir(), "absent.log")); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("err = %v", err)
	}
}
