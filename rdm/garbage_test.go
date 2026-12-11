package rdm

import (
	"math/rand"
	"testing"
)

// TestGarbageNoPanic 向解码器灌入大量不含任何合法帧的垃圾字节，
// 要求：绝不 panic、绝不越界、统计自洽、单解码器缓冲不随流量增长。
func TestGarbageNoPanic(t *testing.T) {
	rng := rand.New(rand.NewSource(424242))
	col := &Collector{}
	dec := NewDecoder(col.Handle)

	for round := 0; round < 50; round++ {
		size := 1 + rng.Intn(2048)
		junk := make([]byte, size)
		rng.Read(junk)
		// 随机切碎喂入，包括逐字节。
		for len(junk) > 0 {
			step := 1
			if rng.Intn(2) == 0 {
				step = 1 + rng.Intn(len(junk))
			}
			if step > len(junk) {
				step = len(junk)
			}
			if n, err := dec.Write(junk[:step]); err != nil || n != step {
				t.Fatalf("write n=%d err=%v", n, err)
			}
			junk = junk[step:]
		}
	}

	if col.Len() != 0 {
		t.Fatalf("garbage stream produced %d phantom frames", col.Len())
	}
	st := dec.Stats()
	if st.FramesOK != 0 || st.BytesWritten == 0 {
		t.Fatalf("unexpected stats on garbage: %+v", st)
	}
	if dec.n < 0 || dec.n > maxFrameLen {
		t.Fatalf("internal buffer out of bounds: n=%d", dec.n)
	}

	// 垃圾流之后紧跟一个合法帧，解码器必须仍能正常定界。
	good, err := MarshalFrame(makeFrame(123))
	if err != nil {
		t.Fatal(err)
	}
	if _, err := dec.Write(good); err != nil {
		t.Fatal(err)
	}
	frames := col.Frames()
	if len(frames) != 1 {
		t.Fatalf("recovery after garbage: got %d frames", len(frames))
	}
}

// TestAllZeroAndAllCC 覆盖两类最容易触发边界 bug 的规则输入。
func TestAllZeroAndAllCC(t *testing.T) {
	for _, stream := range [][]byte{
		make([]byte, 5000),
		bytesRepeating(StartCode, 5000),
		bytesRepeating(SubStartCode, 5000),
		{StartCode, SubStartCode, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
	} {
		col := &Collector{}
		dec := NewDecoder(col.Handle)
		for _, b := range stream {
			if _, err := dec.Write([]byte{b}); err != nil {
				t.Fatal(err)
			}
		}
		if col.Len() != 0 {
			t.Fatalf("pattern produced %d phantom frames", col.Len())
		}
	}
}

func bytesRepeating(b byte, n int) []byte {
	out := make([]byte, n)
	for i := range out {
		out[i] = b
	}
	return out
}
