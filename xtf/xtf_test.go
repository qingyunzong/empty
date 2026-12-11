package xtf

import (
	"bytes"
	"errors"
	"fmt"
	"io"
	"math/rand"
	"reflect"
	"runtime"
	"sync"
	"testing"
	"unsafe"
)

// chunkReader 以受控的任意切片大小吐出数据，用于验证解析与分块无关。
type chunkReader struct {
	data []byte
	step int
	rng  *rand.Rand
}

func (r *chunkReader) Read(p []byte) (int, error) {
	if len(r.data) == 0 {
		return 0, io.EOF
	}
	n := r.step
	if n <= 0 {
		n = 1 + r.rng.Intn(7)
	}
	if n > len(p) {
		n = len(p)
	}
	if n > len(r.data) {
		n = len(r.data)
	}
	copy(p, r.data[:n])
	r.data = r.data[n:]
	return n, nil
}

func buildStream(tb testing.TB, sidePkts, genericPkts int) []byte {
	tb.Helper()
	var buf bytes.Buffer
	fh := FileHeader{SystemType: 1, NumberOfSonarCh: 2}
	enc, err := NewEncoder(&buf, fh)
	if err != nil {
		tb.Fatalf("NewEncoder: %v", err)
	}
	formats := []SampleFormat{SampleByte, SampleInt16, SampleInt32, SampleFloat32}
	for i := 0; i < sidePkts; i++ {
		fm := formats[i%len(formats)]
		bps := fm.BytesPerSample()
		per := 32 + i*8
		chans := []ChannelData{
			{ChannelNumber: 0, Gain: uint16(i), Samples: make([]byte, per*bps)},
			{ChannelNumber: 1, Gain: uint16(i + 1), Samples: make([]byte, per*bps)},
		}
		for c := range chans {
			for k := range chans[c].Samples {
				chans[c].Samples[k] = byte(i + c + k)
			}
		}
		h := SideScanHeader{
			SubChannelNumber: byte(i % 2),
			NumChansToFollow: 2,
			NumSamples:       uint16(per),
			PingNumber:       uint32(i),
			SampleFormat:     fm,
			SlantRange:       12.5,
			Khz:              450,
		}
		if err := enc.WriteSideScan(h, chans); err != nil {
			tb.Fatalf("WriteSideScan %d: %v", i, err)
		}
	}
	for i := 0; i < genericPkts; i++ {
		body := []byte(fmt.Sprintf("generic-payload-%d", i))
		if err := enc.WritePacket(HeaderAttitude, byte(i%4), body); err != nil {
			tb.Fatalf("WritePacket %d: %v", i, err)
		}
	}
	return buf.Bytes()
}

func decodeAll(t *testing.T, r io.Reader) ([]*Packet, error) {
	t.Helper()
	d, err := NewDecoder(r)
	if err != nil {
		return nil, err
	}
	var out []*Packet
	for {
		p, err := d.Next()
		if errors.Is(err, io.EOF) {
			return out, nil
		}
		if err != nil {
			return out, err
		}
		out = append(out, p.Clone())
	}
}

func TestChunkEquivalence(t *testing.T) {
	stream := buildStream(t, 25, 10)
	base, err := decodeAll(t, bytes.NewReader(stream))
	if err != nil {
		t.Fatalf("full-read decode: %v", err)
	}
	if len(base) != 35 {
		t.Fatalf("packet count = %d, want 35", len(base))
	}

	cases := []struct {
		name string
		rd   func() io.Reader
	}{
		{"one-byte", func() io.Reader { return &chunkReader{data: append([]byte(nil), stream...), step: 1} }},
		{"three-byte", func() io.Reader { return &chunkReader{data: append([]byte(nil), stream...), step: 3} }},
		{"seven-byte", func() io.Reader { return &chunkReader{data: append([]byte(nil), stream...), step: 7} }},
		{"random", func() io.Reader {
			return &chunkReader{data: append([]byte(nil), stream...), rng: rand.New(rand.NewSource(42))}
		}},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			got, err := decodeAll(t, tc.rd())
			if err != nil {
				t.Fatalf("decode: %v", err)
			}
			if len(got) != len(base) {
				t.Fatalf("count = %d, want %d", len(got), len(base))
			}
			for i := range base {
				if !reflect.DeepEqual(got[i], base[i]) {
					t.Fatalf("packet %d differs under %s reads", i, tc.name)
				}
			}
		})
	}
}

func TestRoundTripContent(t *testing.T) {
	stream := buildStream(t, 6, 2)
	d, err := NewDecoder(bytes.NewReader(stream))
	if err != nil {
		t.Fatalf("NewDecoder: %v", err)
	}
	if d.FileHeader().SystemType != 1 || d.FileHeader().NumberOfSonarCh != 2 {
		t.Fatalf("file header fields not preserved: %+v", d.FileHeader())
	}
	p, err := d.Next()
	if err != nil {
		t.Fatalf("Next: %v", err)
	}
	if p.HeaderType != HeaderSidescan || p.Magic != packetMagic {
		t.Fatalf("unexpected header: %+v", p)
	}
	if p.SideScan == nil || p.SideScan.PingNumber != 0 || p.SideScan.SampleFormat != SampleByte {
		t.Fatalf("sidescan header not parsed: %+v", p.SideScan)
	}
	if p.SideScan.SlantRange != 12.5 || p.SideScan.Khz != 450 {
		t.Fatalf("float/uint fields mismatch: %+v", p.SideScan)
	}
	if len(p.Channels) != 2 {
		t.Fatalf("channels = %d, want 2", len(p.Channels))
	}
	if p.Channels[0].NumSamples != 32 || len(p.Channels[0].Samples) != 32 {
		t.Fatalf("channel sample layout wrong: %+v", p.Channels[0])
	}
	if p.Channels[0].Samples[5] != byte(0+0+5) {
		t.Fatalf("sample payload content mismatch")
	}
	if int(p.NumBytesThisRecord) != len(p.Raw) {
		t.Fatalf("Raw length %d != record length %d", len(p.Raw), p.NumBytesThisRecord)
	}

	// 别名语义：Clone 必须与下一次 Next 解耦。
	saved := p.Clone()
	for range 7 {
		if _, err := d.Next(); err != nil {
			t.Fatalf("drain: %v", err)
		}
	}
	if saved.Channels[1].Samples[3] != byte(0+1+3) {
		t.Fatalf("Clone did not preserve samples after Next")
	}
}

func TestMalformedHeaders(t *testing.T) {
	t.Run("file magic", func(t *testing.T) {
		bad := make([]byte, FileHeaderSize)
		copy(bad, "NOPE____")
		_, err := NewDecoder(bytes.NewReader(bad))
		if !errors.Is(err, ErrBadFileMagic) {
			t.Fatalf("err = %v, want ErrBadFileMagic", err)
		}
	})
	t.Run("short file header", func(t *testing.T) {
		_, err := NewDecoder(bytes.NewReader(make([]byte, 500)))
		if !errors.Is(err, ErrShortFileHeader) {
			t.Fatalf("err = %v, want ErrShortFileHeader", err)
		}
	})

	stream := buildStream(t, 1, 0)
	pktStart := FileHeaderSize
	sideLen := int(binaryLittleU32(stream[pktStart+6:]))

	corrupt := func(mut func(rec []byte)) []byte {
		out := append([]byte(nil), stream...)
		mut(out[pktStart : pktStart+sideLen])
		return out
	}

	t.Run("bad packet magic", func(t *testing.T) {
		bad := corrupt(func(rec []byte) { rec[0] = 0x00 })
		_, err := decodeAll(t, bytes.NewReader(bad))
		if !errors.Is(err, ErrBadPacketMagic) {
			t.Fatalf("err = %v, want ErrBadPacketMagic", err)
		}
	})
	t.Run("record shorter than header", func(t *testing.T) {
		bad := corrupt(func(rec []byte) { binaryPutU32(rec[6:], PacketHeaderSize) })
		_, err := decodeAll(t, bytes.NewReader(bad))
		if !errors.Is(err, ErrRecordTooShort) {
			t.Fatalf("err = %v, want ErrRecordTooShort", err)
		}
	})
	t.Run("record too large", func(t *testing.T) {
		bad := corrupt(func(rec []byte) { binaryPutU32(rec[6:], maxRecordSize+1) })
		_, err := decodeAll(t, bytes.NewReader(bad))
		if !errors.Is(err, ErrRecordTooLarge) {
			t.Fatalf("err = %v, want ErrRecordTooLarge", err)
		}
	})
	t.Run("zero channels", func(t *testing.T) {
		bad := corrupt(func(rec []byte) { binaryPutU16(rec[4:], 0) })
		_, err := decodeAll(t, bytes.NewReader(bad))
		if !errors.Is(err, ErrBadChannelCount) {
			t.Fatalf("err = %v, want ErrBadChannelCount", err)
		}
	})
	t.Run("too many channels", func(t *testing.T) {
		bad := corrupt(func(rec []byte) { binaryPutU16(rec[4:], maxChannels+1) })
		_, err := decodeAll(t, bytes.NewReader(bad))
		if !errors.Is(err, ErrBadChannelCount) {
			t.Fatalf("err = %v, want ErrBadChannelCount", err)
		}
	})
	t.Run("channel headers overflow record", func(t *testing.T) {
		bad := corrupt(func(rec []byte) {
			binaryPutU16(rec[4:], maxChannels)
			binaryPutU32(rec[6:], SideScanHeaderSize+10)
		})
		_, err := decodeAll(t, bytes.NewReader(bad))
		if !errors.Is(err, ErrUnexpectedEOF) {
			t.Fatalf("err = %v, want ErrUnexpectedEOF", err)
		}
	})
	t.Run("samples not aligned", func(t *testing.T) {
		bad := corrupt(func(rec []byte) {
			// 2 通道、每采样 2 字节，但记录载荷改成奇数。
			rec[24] = byte(SampleInt16)
			binaryPutU32(rec[6:], uint32(sideLen)+1)
		})
		bad = append(bad, 0) // 让加长 1 字节的记录在流中完整可见
		_, err := decodeAll(t, bytes.NewReader(bad))
		if !errors.Is(err, ErrSamplesNotAligned) {
			t.Fatalf("err = %v, want ErrSamplesNotAligned", err)
		}
	})
	t.Run("unknown sample format", func(t *testing.T) {
		bad := corrupt(func(rec []byte) { rec[24] = byte(SampleNotValid) })
		_, err := decodeAll(t, bytes.NewReader(bad))
		if !errors.Is(err, ErrSamplesNotAligned) {
			t.Fatalf("err = %v, want ErrSamplesNotAligned", err)
		}
	})
	t.Run("misaligned magic byte", func(t *testing.T) {
		// 在文件头之后插入一个垃圾字节，0xFACE 同步字整体错位。
		bad := append([]byte(nil), stream...)
		bad = append(bad[:pktStart], append([]byte{0x00}, bad[pktStart:]...)...)
		_, err := decodeAll(t, bytes.NewReader(bad))
		if !errors.Is(err, ErrBadPacketMagic) {
			t.Fatalf("err = %v, want ErrBadPacketMagic", err)
		}
	})
}

func TestTruncationNeverPanics(t *testing.T) {
	stream := buildStream(t, 3, 2)
	steps := []int{1, 2, 3, 5, 9, 16, 63, 100, 1023, 1024, 1025, 1200}
	for _, cut := range steps {
		if cut >= len(stream) {
			continue
		}
		t.Run(fmt.Sprintf("cut-%d", cut), func(t *testing.T) {
			for _, step := range []int{1, 3, 0} {
				var r io.Reader = &chunkReader{data: append([]byte(nil), stream[:cut]...), step: step, rng: rand.New(rand.NewSource(1))}
				func() {
					defer func() {
						if rec := recover(); rec != nil {
							t.Fatalf("panic at cut=%d step=%d: %v", cut, step, rec)
						}
					}()
					d, err := NewDecoder(r)
					if err != nil {
						if errors.Is(err, ErrShortFileHeader) {
							return
						}
						t.Fatalf("unexpected header err: %v", err)
					}
					for {
						if _, err := d.Next(); err != nil {
							if errors.Is(err, io.EOF) || errors.Is(err, ErrUnexpectedEOF) ||
								errors.Is(err, ErrBadPacketMagic) || errors.Is(err, ErrRecordTooShort) ||
								errors.Is(err, ErrSamplesNotAligned) || errors.Is(err, ErrBadChannelCount) {
								return
							}
							t.Fatalf("unexpected err at cut=%d: %v", cut, err)
						}
					}
				}()
			}
		})
	}
}

func TestConcurrentDecodersNoRace(t *testing.T) {
	stream := buildStream(t, 40, 10)
	var wg sync.WaitGroup
	for g := 0; g < runtime.GOMAXPROCS(0)*2; g++ {
		wg.Add(1)
		go func(seed int64) {
			defer wg.Done()
			r := &chunkReader{data: append([]byte(nil), stream...), rng: rand.New(rand.NewSource(seed))}
			d, err := NewDecoder(r)
			if err != nil {
				t.Errorf("NewDecoder: %v", err)
				return
			}
			count := 0
			for {
				p, err := d.Next()
				if errors.Is(err, io.EOF) {
					break
				}
				if err != nil {
					t.Errorf("Next: %v", err)
					return
				}
				if p.HeaderType == HeaderSidescan && len(p.Channels) == 0 {
					t.Error("sidescan packet without channels")
					return
				}
				_ = p.Clone()
				count++
			}
			if count != 50 {
				t.Errorf("count = %d, want 50", count)
			}
		}(int64(g + 1))
	}
	wg.Wait()
}

func TestWorkingMemoryBound(t *testing.T) {
	const limit = 128 * 1024
	size := int(unsafe.Sizeof(Decoder{}))
	if size > limit {
		t.Fatalf("Decoder struct = %d bytes, exceeds %d", size, limit)
	}
	t.Logf("Decoder resident size = %d bytes (limit %d)", size, limit)

	stream := buildStream(t, 200, 0)
	var m1, m2 runtime.MemStats
	runtime.GC()
	runtime.ReadMemStats(&m1)
	d, err := NewDecoder(bytes.NewReader(stream))
	if err != nil {
		t.Fatalf("NewDecoder: %v", err)
	}
	for {
		if _, err := d.Next(); err != nil {
			if !errors.Is(err, io.EOF) {
				t.Fatalf("Next: %v", err)
			}
			break
		}
	}
	runtime.ReadMemStats(&m2)
	grew := int64(m2.HeapInuse) - int64(m1.HeapInuse)
	if grew > 2*limit {
		t.Fatalf("heap grew %d bytes during a single stream, want <= %d", grew, 2*limit)
	}
}

func TestCheckedArithmetic(t *testing.T) {
	max := ^uint32(0)
	if _, ok := add32(max, 1); ok {
		t.Fatal("add32 did not detect overflow")
	}
	if _, ok := mul32(0xFFFFFFFF, 2); ok {
		t.Fatal("mul32 did not detect overflow")
	}
	if v, ok := mul32(maxChannels, ChannelHeaderSize); !ok || v != maxChannels*ChannelHeaderSize {
		t.Fatalf("mul32 normal case wrong: v=%d ok=%v", v, ok)
	}
	if v, ok := add32(SideScanHeaderSize, 2*ChannelHeaderSize); !ok || v != SideScanHeaderSize+2*ChannelHeaderSize {
		t.Fatal("add32 normal case wrong")
	}
}

func binaryLittleU32(b []byte) uint32 {
	return uint32(b[0]) | uint32(b[1])<<8 | uint32(b[2])<<16 | uint32(b[3])<<24
}

func binaryPutU32(b []byte, v uint32) {
	b[0] = byte(v)
	b[1] = byte(v >> 8)
	b[2] = byte(v >> 16)
	b[3] = byte(v >> 24)
}

func binaryPutU16(b []byte, v uint16) {
	b[0] = byte(v)
	b[1] = byte(v >> 8)
}

func BenchmarkDecodeSideScan(b *testing.B) {
	var buf bytes.Buffer
	enc, err := NewEncoder(&buf, FileHeader{})
	if err != nil {
		b.Fatal(err)
	}
	chans := []ChannelData{
		{ChannelNumber: 0, Samples: make([]byte, 128)},
		{ChannelNumber: 1, Samples: make([]byte, 128)},
	}
	const packets = 2000
	for i := 0; i < packets; i++ {
		h := SideScanHeader{NumChansToFollow: 2, NumSamples: 128, PingNumber: uint32(i), SampleFormat: SampleByte}
		if err := enc.WriteSideScan(h, chans); err != nil {
			b.Fatal(err)
		}
	}
	stream := buf.Bytes()
	b.ReportAllocs()
	b.SetBytes(int64(len(stream) - FileHeaderSize))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		d, err := NewDecoder(bytes.NewReader(stream))
		if err != nil {
			b.Fatal(err)
		}
		n := 0
		for {
			p, err := d.Next()
			if errors.Is(err, io.EOF) {
				break
			}
			if err != nil {
				b.Fatal(err)
			}
			if p.HeaderType != HeaderSidescan {
				b.Fatalf("unexpected type %d", p.HeaderType)
			}
			n++
		}
		if n != packets {
			b.Fatalf("decoded %d packets", n)
		}
	}
}

func BenchmarkDecodeOneByteReads(b *testing.B) {
	var buf bytes.Buffer
	enc, err := NewEncoder(&buf, FileHeader{})
	if err != nil {
		b.Fatal(err)
	}
	chans := []ChannelData{{Samples: make([]byte, 64)}, {Samples: make([]byte, 64)}}
	const packets = 500
	for i := 0; i < packets; i++ {
		h := SideScanHeader{NumChansToFollow: 2, NumSamples: 64, PingNumber: uint32(i), SampleFormat: SampleByte}
		if err := enc.WriteSideScan(h, chans); err != nil {
			b.Fatal(err)
		}
	}
	stream := buf.Bytes()
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		d, err := NewDecoder(&chunkReader{data: append([]byte(nil), stream...), step: 1})
		if err != nil {
			b.Fatal(err)
		}
		n := 0
		for {
			if _, err := d.Next(); errors.Is(err, io.EOF) {
				break
			} else if err != nil {
				b.Fatal(err)
			}
			n++
		}
		if n != packets {
			b.Fatalf("decoded %d", n)
		}
	}
}

func FuzzDecoderNoPanic(f *testing.F) {
	stream := buildStream(f, 3, 1)
	f.Add(stream)
	f.Add(stream[:FileHeaderSize])
	f.Add(make([]byte, FileHeaderSize+PacketHeaderSize))
	f.Fuzz(func(t *testing.T, data []byte) {
		if len(data) < FileHeaderSize {
			return
		}
		defer func() {
			if rec := recover(); rec != nil {
				t.Fatalf("panic: %v", rec)
			}
		}()
		d, err := NewDecoder(bytes.NewReader(data))
		if err != nil {
			return
		}
		for {
			p, err := d.Next()
			if err != nil {
				return
			}
			if p.HeaderType == HeaderSidescan {
				_ = p.Clone()
			}
		}
	})
}

func FuzzChunkedEquivalence(f *testing.F) {
	stream := buildStream(f, 4, 1)
	f.Add(1)
	f.Add(3)
	f.Add(7)
	f.Fuzz(func(t *testing.T, step int) {
		if step <= 0 {
			step = 1
		}
		full, err := decodeAll(t, bytes.NewReader(append([]byte(nil), stream...)))
		if err != nil {
			t.Fatal(err)
		}
		chunked, err := decodeAll(t, &chunkReader{data: append([]byte(nil), stream...), step: step})
		if err != nil {
			t.Fatal(err)
		}
		if len(full) != len(chunked) {
			t.Fatalf("count mismatch %d vs %d", len(full), len(chunked))
		}
		for i := range full {
			if !reflect.DeepEqual(full[i], chunked[i]) {
				t.Fatalf("packet %d differs at step %d", i, step)
			}
		}
	})
}
