package chblock_test

import (
	"bytes"
	"errors"
	"io"
	"testing"

	ch "prescreen.local/ps-ae45395211/chblock"
)

func TestNativeBlockStreamPreservesBlockBoundaries(t *testing.T) {
	first, err := ch.EncodeNative(sampleBlock())
	if err != nil {
		t.Fatal(err)
	}
	second, err := ch.EncodeNative(sampleBlock())
	if err != nil {
		t.Fatal(err)
	}
	data := append(append([]byte{}, first...), second...)

	stream, err := ch.NewNativeBlockStream(bytes.NewReader(data), ch.WithMemoryBudget(64<<20))
	if err != nil {
		t.Fatal(err)
	}
	for blockIndex := 0; blockIndex < 2; blockIndex++ {
		block, err := stream.Next()
		if err != nil {
			t.Fatalf("block %d Next: %v", blockIndex, err)
		}
		if block.Rows != 3 || len(block.Columns) != 7 {
			t.Fatalf("block %d shape mismatch: rows=%d cols=%d", blockIndex, block.Rows, len(block.Columns))
		}
		if got := block.Columns[0].Values[0].U; got != 1 {
			t.Fatalf("block %d first id=%d", blockIndex, got)
		}
	}
	if _, err := stream.Next(); !errors.Is(err, io.EOF) {
		t.Fatalf("expected clean EOF after two blocks, got %v", err)
	}

	oneByteStream, err := ch.NewNativeBlockStream(&ch.OneByteReader{R: bytes.NewReader(data)}, ch.WithMemoryBudget(64<<20))
	if err != nil {
		t.Fatal(err)
	}
	for blockIndex := 0; blockIndex < 2; blockIndex++ {
		block, err := oneByteStream.Next()
		if err != nil {
			t.Fatalf("one-byte block %d: %v", blockIndex, err)
		}
		if block.Columns[3].Values[0].Array[0].Array[0].U != 1 {
			t.Fatalf("one-byte nested value mismatch at block %d", blockIndex)
		}
	}
	if _, err := oneByteStream.Next(); !errors.Is(err, io.EOF) {
		t.Fatalf("one-byte expected EOF, got %v", err)
	}
}

func TestNativeTCPBlockStream(t *testing.T) {
	b := sampleBlock()
	b.Info = ch.BlockInfo{Present: true, Bucket: -1}
	data, err := ch.EncodeNativeTCP(b)
	if err != nil {
		t.Fatal(err)
	}
	stream, err := ch.NewNativeTCPBlockStream(bytes.NewReader(append(data, data...)))
	if err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 2; i++ {
		block, err := stream.Next()
		if err != nil {
			t.Fatalf("TCP stream block %d: %v", i, err)
		}
		if block.Info.Bucket != -1 {
			t.Fatalf("BlockInfo bucket=%d", block.Info.Bucket)
		}
	}
	if _, err := stream.Next(); !errors.Is(err, io.EOF) {
		t.Fatalf("expected EOF, got %v", err)
	}
}

func TestCustomSerializationFlag(t *testing.T) {
	var w wireBuilder
	w.varuint(1).varuint(1)
	w.string("id").string("UInt64")
	w.byte(0) // has_custom_serialization=false
	w.u64(42)
	data := w.bytes()

	block, err := ch.DecodeNative(bytes.NewReader(data), ch.WithCustomSerializationHeader())
	if err != nil {
		t.Fatalf("decode with custom flag: %v", err)
	}
	if block.Columns[0].Values[0].U != 42 {
		t.Fatalf("value=%d want 42", block.Columns[0].Values[0].U)
	}

	w2 := wireBuilder{}
	w2.varuint(1).varuint(1).string("id").string("UInt64").byte(1)
	_, err = ch.DecodeNative(bytes.NewReader(w2.bytes()), ch.WithCustomSerializationHeader())
	expectCode(t, err, ch.CodeUnsupportedType)
}
