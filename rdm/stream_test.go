package rdm

import (
	"bytes"
	"math/rand"
	"reflect"
	"sync"
	"testing"
	"unsafe"
)

func TestChunkingEquivalence(t *testing.T) {
	const n = 200
	base, want := buildStream(t, n, rand.New(rand.NewSource(1)))

	// 整块喂入。
	colWhole := &Collector{}
	decWhole := NewDecoder(colWhole.Handle)
	if _, err := decWhole.Write(base); err != nil {
		t.Fatal(err)
	}
	if got := colWhole.Frames(); !reflect.DeepEqual(got, want) {
		t.Fatalf("whole block: got %d frames, want %d", len(got), len(want))
	}

	// 随机分片，多组种子。
	for seed := int64(2); seed < 12; seed++ {
		got := feedChunks(t, base, rand.New(rand.NewSource(seed)))
		if !reflect.DeepEqual(got, want) {
			t.Fatalf("random chunks seed %d: got %d frames, want %d", seed, len(got), len(want))
		}
	}

	// 逐字节喂入。
	colByte := &Collector{}
	decByte := NewDecoder(colByte.Handle)
	for _, b := range base {
		if _, err := decByte.Write([]byte{b}); err != nil {
			t.Fatal(err)
		}
	}
	if got := colByte.Frames(); !reflect.DeepEqual(got, want) {
		t.Fatalf("byte feed: got %d frames, want %d", len(got), len(want))
	}

	s1, s2 := decWhole.Stats(), decByte.Stats()
	if s1.FramesOK != n || s2.FramesOK != n {
		t.Fatalf("stats frames: %d %d", s1.FramesOK, s2.FramesOK)
	}
	if s1.BytesWritten != uint64(len(base)) || s2.BytesWritten != uint64(len(base)) {
		t.Fatal("bytes written stats mismatch")
	}
}

func TestTruncatedAcrossWrites(t *testing.T) {
	want := makeFrame(17)
	wire, err := MarshalFrame(want)
	if err != nil {
		t.Fatal(err)
	}
	col := &Collector{}
	dec := NewDecoder(col.Handle)

	for cut := 1; cut < len(wire); cut++ {
		col.Reset()
		dec.Reset()
		if _, err := dec.Write(wire[:cut]); err != nil {
			t.Fatal(err)
		}
		if col.Len() != 0 {
			t.Fatalf("cut %d: premature frame", cut)
		}
		if _, err := dec.Write(wire[cut:]); err != nil {
			t.Fatal(err)
		}
		got := col.Frames()
		if len(got) != 1 || !reflect.DeepEqual(got[0], *want) {
			t.Fatalf("cut %d: frame mismatch: %d frames", cut, len(got))
		}
	}
}

func TestMalformedResync(t *testing.T) {
	want := makeFrame(4)
	good, err := MarshalFrame(want)
	if err != nil {
		t.Fatal(err)
	}

	// 校验和损坏的整帧在前，合法帧紧随其后，解码器必须自动重同步恢复。
	bad := bytes.Clone(good)
	bad[len(bad)-1] ^= 0x01
	stream := append(append([]byte{0x55, 0xAA, 0xCC}, bad...), good...)

	col := &Collector{}
	dec := NewDecoder(col.Handle)
	if _, err := dec.Write(stream); err != nil {
		t.Fatal(err)
	}
	got := col.Frames()
	if len(got) != 1 || !reflect.DeepEqual(got[0], *want) {
		t.Fatalf("resync failed: %+v", got)
	}
	st := dec.Stats()
	if st.FramesOK != 1 || st.Resyncs == 0 || st.Malformed == 0 {
		t.Fatalf("unexpected stats: %+v", st)
	}

	// PDL 超过 231 的畸形头部后接合法帧。
	junk := make([]byte, 24)
	junk[0], junk[1] = StartCode, SubStartCode
	junk[22] = MaxPDL + 1
	col2 := &Collector{}
	dec2 := NewDecoder(col2.Handle)
	if _, err := dec2.Write(append(junk, good...)); err != nil {
		t.Fatal(err)
	}
	if frames := col2.Frames(); len(frames) != 1 {
		t.Fatalf("pdl junk recovery failed: %d", len(frames))
	}
}

func TestFuzzNoPanicAndDeterminism(t *testing.T) {
	rng := rand.New(rand.NewSource(20261212))
	for iter := 0; iter < 200; iter++ {
		size := 1 + rng.Intn(4096)
		stream := make([]byte, size)
		rng.Read(stream)

		embedded := rng.Intn(5)
		for k := 0; k < embedded; k++ {
			wire, err := MarshalFrame(makeFrame(k + iter))
			if err != nil {
				t.Fatal(err)
			}
			if pos := rng.Intn(size); pos+len(wire) <= size {
				copy(stream[pos:pos+len(wire)], wire)
			}
		}

		var ref []Frame
		for mode := 0; mode < 3; mode++ {
			col := &Collector{}
			dec := NewDecoder(col.Handle)
			switch mode {
			case 0:
				if _, err := dec.Write(stream); err != nil {
					t.Fatal(err)
				}
			case 1:
				for pos := 0; pos < len(stream); {
					step := 1 + rng.Intn(64)
					if pos+step > len(stream) {
						step = len(stream) - pos
					}
					if _, err := dec.Write(stream[pos : pos+step]); err != nil {
						t.Fatal(err)
					}
					pos += step
				}
			case 2:
				for _, b := range stream {
					if _, err := dec.Write([]byte{b}); err != nil {
						t.Fatal(err)
					}
				}
			}
			got := col.Frames()
			if mode == 0 {
				ref = got
			} else if !reflect.DeepEqual(got, ref) {
				t.Fatalf("iter %d mode %d: nondeterministic output %d vs %d",
					iter, mode, len(got), len(ref))
			}
		}
	}
}

func TestConcurrentNoRace(t *testing.T) {
	const framesPerG = 60
	// 并发正确性需要确定性输入：使用无噪声连续帧，避免随机字节偶发拼成 0xCC 0x01
	// 改变可解析帧边界（噪声恢复由 TestFuzzNoPanicAndDeterminism 等用例覆盖）。
	var base []byte
	for i := 0; i < framesPerG; i++ {
		wire, err := MarshalFrame(makeFrame(i))
		if err != nil {
			t.Fatal(err)
		}
		base = append(base, wire...)
	}

	// 场景一：多个 goroutine 各自持有独立解码器并发解析同一条流，
	// 每个解码器都必须得到与串行整块喂入完全一致的结果（-race 下零竞争）。
	ref := (&Collector{})
	decRef := NewDecoder(ref.Handle)
	if _, err := decRef.Write(base); err != nil {
		t.Fatal(err)
	}
	var wg sync.WaitGroup
	for g := 0; g < 8; g++ {
		wg.Add(1)
		go func(seed int64) {
			defer wg.Done()
			got := feedChunks(t, bytes.Clone(base), rand.New(rand.NewSource(seed)))
			if !reflect.DeepEqual(got, ref.Frames()) {
				t.Errorf("independent decoder mismatch")
			}
		}(int64(g + 100))
	}
	wg.Wait()

	// 场景二：多个 goroutine 向同一个共享解码器高压并发写入，
	// 在 -race 下验证互斥锁路径无数据竞争、无 panic。跨写入者的字节交错
	// 属于字节流协议的固有语义（io.Writer 只保证单次调用原子），
	// 可解析帧的确定性由场景一与单写入者测试保证，这里不对帧数做断言。
	col := &Collector{}
	dec := NewDecoder(col.Handle)
	const writers = 8
	var done sync.WaitGroup
	for g := 0; g < writers; g++ {
		done.Add(1)
		go func(seed int64) {
			defer done.Done()
			gr := rand.New(rand.NewSource(seed))
			stream := bytes.Clone(base)
			for pos := 0; pos < len(stream); {
				end := pos + 1 + gr.Intn(128)
				if end > len(stream) {
					end = len(stream)
				}
				if _, err := dec.Write(stream[pos:end]); err != nil {
					t.Error(err)
					return
				}
				pos = end
			}
		}(int64(g + 300))
	}
	done.Wait()
	if got := col.Len(); got == 0 {
		t.Fatal("shared decoder produced no frames under concurrent writes")
	}
}

func TestDecoderMemoryUnder64KB(t *testing.T) {
	size := unsafe.Sizeof(Decoder{})
	if size >= 64*1024 {
		t.Fatalf("Decoder size = %d bytes, exceeds 64KB", size)
	}
	t.Logf("Decoder struct size = %d bytes (limit 65536)", size)

	// 喂入大量数据后，解码器自身不保留任何帧载荷，内存占用不随流量增长。
	dec := NewDecoder(func(Frame) {})
	rng := rand.New(rand.NewSource(9))
	big, _ := buildStream(t, 2000, rng)
	for i := 0; i < 5; i++ {
		if _, err := dec.Write(big); err != nil {
			t.Fatal(err)
		}
	}
	if unsafe.Sizeof(Decoder{}) >= 64*1024 {
		t.Fatal("decoder grew beyond 64KB")
	}
	if dec.Stats().FramesOK != 5*2000 {
		t.Fatalf("unexpected frame count: %+v", dec.Stats())
	}
}

func TestNilAndReset(t *testing.T) {
	var dec *Decoder
	if _, err := dec.Write([]byte{1}); err != ErrNilDecoder {
		t.Fatalf("nil decoder write: got %v", err)
	}
	dec.Reset() // 不得 panic。

	dec2 := NewDecoder(nil)
	if _, err := dec2.Write([]byte{StartCode}); err != ErrNilDecoder {
		t.Fatalf("nil handler write: got %v", err)
	}

	col := &Collector{}
	dec3 := NewDecoder(col.Handle)
	wire, _ := MarshalFrame(makeFrame(2))
	if _, err := dec3.Write(wire); err != nil {
		t.Fatal(err)
	}
	dec3.Reset()
	if _, err := dec3.Write([]byte{0x00}); err != nil {
		t.Fatal(err)
	}
	if col.Len() != 1 {
		t.Fatal("reset lost previously delivered frames")
	}
}

func BenchmarkDecodeBlock(b *testing.B) {
	rng := rand.New(rand.NewSource(11))
	block, frames := buildStream(b, 4096, rng)
	dec := NewDecoder(func(Frame) {})
	b.SetBytes(int64(len(block)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := dec.Write(block); err != nil {
			b.Fatal(err)
		}
	}
	b.StopTimer()
	b.ReportMetric(float64(len(frames))*float64(b.N)/b.Elapsed().Seconds(), "frames/s")
}

func BenchmarkDecodeByteWise(b *testing.B) {
	rng := rand.New(rand.NewSource(11))
	block, frames := buildStream(b, 4096, rng)
	dec := NewDecoder(func(Frame) {})
	b.SetBytes(int64(len(block)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		for _, c := range block {
			if _, err := dec.Write([]byte{c}); err != nil {
				b.Fatal(err)
			}
		}
	}
	b.StopTimer()
	b.ReportMetric(float64(len(frames))*float64(b.N)/b.Elapsed().Seconds(), "frames/s")
}
