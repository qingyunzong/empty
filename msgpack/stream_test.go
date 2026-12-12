package msgpack

import (
	"bytes"
	"errors"
	"io"
	"sync"
	"testing"
)

func buildWire(t *testing.T) ([]byte, []Value) {
	t.Helper()
	var wire []byte
	var want []Value
	for _, v := range sampleValues() {
		raw, err := Marshal(v)
		if err != nil {
			t.Fatal(err)
		}
		wire = append(wire, raw...)
		want = append(want, v)
	}
	return wire, want
}

func assertEvents(t *testing.T, mode string, got, want []Value) {
	t.Helper()
	if len(got) != len(want) {
		t.Fatalf("mode %s got %d events want %d", mode, len(got), len(want))
	}
	for i := range want {
		if !got[i].Equal(want[i]) {
			t.Fatalf("mode %s event %d mismatch", mode, i)
		}
	}
}

func TestFeedingEquivalence(t *testing.T) {
	wire, want := buildWire(t)
	for _, mode := range []string{"whole", "random", "byte"} {
		got := feedAndCollect(t, wire, mode)
		assertEvents(t, mode, got, want)
	}
}

func TestReaderDecoderEquivalence(t *testing.T) {
	wire, want := buildWire(t)
	for _, mode := range []string{"whole", "random", "byte"} {
		dec := NewDecoder(&chunkReader{chunks: splitBytes(wire, mode, 99)})
		var got []Value
		for {
			v, err := dec.Next()
			if errors.Is(err, io.EOF) {
				break
			}
			if err != nil {
				t.Fatalf("mode %s: %v", mode, err)
			}
			got = append(got, v)
		}
		assertEvents(t, mode, got, want)
	}
}

func TestTruncatedMidFrame(t *testing.T) {
	raw, _ := Marshal(StringValue("abcdefghij"))
	for cut := 1; cut < len(raw); cut++ {
		dec := NewDecoder(bytes.NewReader(raw[:cut]))
		_, err := dec.Next()
		if !errors.Is(err, ErrTruncated) {
			t.Fatalf("cut %d want ErrTruncated got %v", cut, err)
		}
	}
}

func TestStreamRejectsMalformedAcrossFeeds(t *testing.T) {
	// 半包期间只能得到 ErrIncomplete；数据到齐后必须暴露与整块一致的硬错误。
	bad := []byte{0x82, 0x01}
	_, _, wholeErr := Decode(bad)
	sd := NewStreamDecoder()
	for i, b := range bad {
		if err := sd.Feed([]byte{b}); err != nil {
			t.Fatal(err)
		}
		_, err := sd.Next()
		if i < len(bad)-1 && !errors.Is(err, ErrIncomplete) {
			t.Fatalf("partial feed %d want ErrIncomplete got %v", i, err)
		}
	}
	sd.End()
	_, streamErr := sd.Next()
	if !errors.Is(streamErr, wholeErr) {
		t.Fatalf("stream err %v != whole err %v", streamErr, wholeErr)
	}
	if _, err := sd.Next(); !errors.Is(err, wholeErr) {
		t.Fatalf("sticky error lost: %v", err)
	}
}

func TestBufferHardLimit(t *testing.T) {
	sd := NewStreamDecoder()
	header := []byte{0xdb, 0x00, 0x10, 0x00, 0x00} // str32 声明 1 MiB
	if err := sd.Feed(header); err != nil {
		t.Fatalf("header feed: %v", err)
	}
	if _, err := sd.Next(); !errors.Is(err, ErrIncomplete) {
		t.Fatalf("want incomplete got %v", err)
	}
	big := make([]byte, MaxBuffer)
	err := sd.Feed(big)
	if !errors.Is(err, ErrFrameTooLarge) {
		t.Fatalf("want ErrFrameTooLarge got %v", err)
	}
	if sd.Cap() > MaxBuffer {
		t.Fatalf("working set %d exceeds %d", sd.Cap(), MaxBuffer)
	}
}

func TestWorkingSetStaysBounded(t *testing.T) {
	raw, _ := Marshal(MapValue(
		KV(StringValue("id"), IntValue(7)),
		KV(StringValue("ev"), StringValue("tick")),
	))
	sd := NewStreamDecoder()
	var wire bytes.Buffer
	for i := 0; i < 2000; i++ {
		wire.Write(raw)
	}
	count := 0
	for _, b := range wire.Bytes() {
		if err := sd.Feed([]byte{b}); err != nil {
			t.Fatal(err)
		}
		for {
			_, err := sd.Next()
			if errors.Is(err, ErrIncomplete) {
				break
			}
			if err != nil {
				t.Fatal(err)
			}
			count++
		}
		if sd.Cap() > MaxBuffer {
			t.Fatalf("cap grew to %d", sd.Cap())
		}
	}
	if count != 2000 {
		t.Fatalf("decoded %d events want 2000", count)
	}
}

func TestDepthLimit(t *testing.T) {
	// 构造远超 MaxDepth 的嵌套数组。
	raw := bytes.Repeat([]byte{0x91}, MaxDepth+10)
	raw = append(raw, 0x01)
	sd := NewStreamDecoder()
	if err := sd.Feed(raw); err != nil {
		t.Fatal(err)
	}
	if _, err := sd.Next(); !errors.Is(err, ErrDepthExceeded) {
		t.Fatalf("want ErrDepthExceeded got %v", err)
	}
}

func TestConcurrentDecodersNoRace(t *testing.T) {
	wire, want := buildWire(t)
	const goroutines = 64
	var wg sync.WaitGroup
	errCh := make(chan error, goroutines)
	for g := 0; g < goroutines; g++ {
		wg.Add(1)
		go func(seed int64) {
			defer wg.Done()
			mode := "random"
			if seed%2 == 0 {
				mode = "byte"
			}
			dec := NewDecoder(&chunkReader{chunks: splitBytes(wire, mode, seed)})
			var got []Value
			for {
				v, err := dec.Next()
				if errors.Is(err, io.EOF) {
					break
				}
				if err != nil {
					errCh <- err
					return
				}
				got = append(got, v)
			}
			if len(got) != len(want) {
				errCh <- errors.New("event count mismatch")
				return
			}
			for i := range want {
				if !got[i].Equal(want[i]) {
					errCh <- errors.New("value mismatch")
					return
				}
			}
		}(int64(g + 1))
	}
	wg.Wait()
	close(errCh)
	for err := range errCh {
		t.Fatal(err)
	}
}

func TestMalformedStressNeverPanics(t *testing.T) {
	// 对畸形语料做随机截断与逐字节喂入，任何路径都只能返回错误。
	defer func() {
		if r := recover(); r != nil {
			t.Fatalf("panic during malformed stress: %v", r)
		}
	}()
	for _, raw := range malformedCorpus() {
		for cut := 0; cut <= len(raw); cut++ {
			part := raw[:cut]
			sd := NewStreamDecoder()
			if err := sd.Feed(part); err != nil && !errors.Is(err, ErrFrameTooLarge) {
				t.Fatalf("unexpected feed error: %v", err)
			}
			_, _ = sd.Next()
			_, _, _ = Decode(part)
		}
	}
}
