package tracebatch

import (
	"bytes"
	"testing"
)

func TestReencodeArbitraryChunking(t *testing.T) {
	batch := richBatch()
	encoded, err := Encode(batch)
	if err != nil {
		t.Fatal(err)
	}

	for _, chunkSize := range []int{1, 2, 3, 17, 64, 4096} {
		var output bytes.Buffer
		stats, err := Reencode(&chunkReader{data: encoded, chunk: chunkSize}, &output)
		if err != nil {
			t.Fatalf("chunk %d Reencode: %v", chunkSize, err)
		}
		if !bytes.Equal(output.Bytes(), encoded) {
			t.Fatalf("chunk %d re-encoding is not byte-identical", chunkSize)
		}
		if stats.Spans != uint64(len(batch.Spans)) || stats.Batches != 1 {
			t.Fatalf("chunk %d stats = %+v", chunkSize, stats)
		}
	}

	twoBatches := append(append([]byte{}, encoded...), encoded...)
	var output bytes.Buffer
	stats, err := Reencode(&chunkReader{data: twoBatches, chunk: 1}, &output)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(output.Bytes(), twoBatches) {
		t.Fatal("concatenated batches were not losslessly re-encoded")
	}
	if stats.Batches != 2 || stats.Spans != 6 {
		t.Fatalf("unexpected stats: %+v", stats)
	}
}

func TestReencodeRejectsCorruptStream(t *testing.T) {
	encoded, err := Encode(richBatch())
	if err != nil {
		t.Fatal(err)
	}
	for length := 1; length < len(encoded); length += 37 {
		var output bytes.Buffer
		_, err := Reencode(bytes.NewReader(encoded[:length]), &output)
		if err == nil {
			t.Fatalf("prefix %d was accepted", length)
		}
	}
}
