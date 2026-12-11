package rdm

import (
	"bytes"
	"encoding/binary"
	"math/rand"
	"reflect"
	"testing"
)

func makeFrame(seed int) *Frame {
	pdl := seed % (MaxPDL + 1)
	f := &Frame{
		Transaction:  uint8(seed),
		PortID:       1,
		MessageCount: uint8(seed % 4),
		SubDevice:    uint16(seed * 7),
		CommandClass: CommandGet,
		ParameterID:  uint16(0x8000 + seed),
		PDL:          uint8(pdl),
	}
	binary.BigEndian.PutUint16(f.Destination[:2], 0x4D55)
	binary.BigEndian.PutUint32(f.Destination[2:], uint32(seed*131+1))
	binary.BigEndian.PutUint16(f.Source[:2], 0x4D55)
	binary.BigEndian.PutUint32(f.Source[2:], uint32(seed*977+3))
	for i := 0; i < pdl; i++ {
		f.ParamData[i] = uint8(seed*31 + i)
	}
	return f
}

func TestMarshalParseRoundTrip(t *testing.T) {
	for _, seed := range []int{0, 1, 7, 47, 128, 231} {
		orig := makeFrame(seed)
		wire, err := MarshalFrame(orig)
		if err != nil {
			t.Fatalf("seed %d: marshal: %v", seed, err)
		}
		wantML := MinMessageLen + int(orig.PDL)
		if len(wire) != wantML+checksumLen {
			t.Fatalf("seed %d: wire len = %d, want %d", seed, len(wire), wantML+checksumLen)
		}
		if wire[0] != StartCode || wire[1] != SubStartCode {
			t.Fatalf("seed %d: bad start delimiter %#x %#x", seed, wire[0], wire[1])
		}
		got, err := ParseFrame(wire)
		if err != nil {
			t.Fatalf("seed %d: parse: %v", seed, err)
		}
		if !reflect.DeepEqual(got, *orig) {
			t.Fatalf("seed %d: round trip mismatch\n got %+v\nwant %+v", seed, got, *orig)
		}
		if !bytes.Equal(got.Data(), orig.ParamData[:orig.PDL]) {
			t.Fatalf("seed %d: data slice mismatch", seed)
		}
	}
}

func TestAppendFrameReusesBuffer(t *testing.T) {
	f := makeFrame(9)
	dst := make([]byte, 3, 128)
	dst[0], dst[1], dst[2] = 1, 2, 3
	out, err := AppendFrame(dst, f)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(out[:3], []byte{1, 2, 3}) {
		t.Fatal("prefix not preserved")
	}
	parsed, err := ParseFrame(out[3:])
	if err != nil || !reflect.DeepEqual(parsed, *f) {
		t.Fatalf("appended frame invalid: %v", err)
	}
}

func TestMarshalBinaryInterfaces(t *testing.T) {
	orig := makeFrame(55)
	var f Frame
	raw, err := orig.MarshalBinary()
	if err != nil {
		t.Fatal(err)
	}
	if err := f.UnmarshalBinary(raw); err != nil {
		t.Fatal(err)
	}
	if !reflect.DeepEqual(f, *orig) {
		t.Fatal("BinaryMarshaler round trip mismatch")
	}
}

func TestParseFrameErrors(t *testing.T) {
	good, err := MarshalFrame(makeFrame(3))
	if err != nil {
		t.Fatal(err)
	}

	cases := []struct {
		name string
		mut  func([]byte) []byte
		want error
	}{
		{"short", func(b []byte) []byte { return b[:20] }, ErrShortFrame},
		{"bad start code", func(b []byte) []byte { b[0] = 0x01; return b }, ErrStartCode},
		{"bad sub start", func(b []byte) []byte { b[1] = 0xCC; return b }, ErrStartCode},
		{"pdl closure mismatch", func(b []byte) []byte {
			// 只篡改 PDL 字段使 24+PDL 与实际帧长不闭合，并重算校验和，
			// 从而隔离 ErrLengthClosure 这一错误类别。
			b[22] += 5
			binary.BigEndian.PutUint16(b[len(b)-2:], Checksum(b[:len(b)-2]))
			return b
		}, ErrLengthClosure},
		{"pdl closure mismatch pdl zero", func(b []byte) []byte {
			b[22] = 0
			binary.BigEndian.PutUint16(b[len(b)-2:], Checksum(b[:len(b)-2]))
			return b
		}, ErrLengthClosure},
		{"bad checksum", func(b []byte) []byte { b[len(b)-1] ^= 0xFF; return b }, ErrChecksum},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			buf := bytes.Clone(good)
			buf = tc.mut(buf)
			if _, err := ParseFrame(buf); err != tc.want {
				t.Fatalf("got %v, want %v", err, tc.want)
			}
		})
	}

	t.Run("pdl exceeds max", func(t *testing.T) {
		buf := bytes.Clone(good)
		buf[22] = MaxPDL + 1
		if _, err := ParseFrame(buf); err != ErrPDL {
			t.Fatalf("got %v, want %v", err, ErrPDL)
		}
	})

	t.Run("oversize", func(t *testing.T) {
		buf := make([]byte, maxFrameLen+1)
		buf[0], buf[1] = StartCode, SubStartCode
		buf[22] = MaxPDL + 2
		if _, err := ParseFrame(buf); err != ErrLongFrame {
			t.Fatalf("got %v, want %v", err, ErrLongFrame)
		}
	})

	t.Run("nil frame marshal", func(t *testing.T) {
		if _, err := MarshalFrame(nil); err != ErrNilFrame {
			t.Fatalf("got %v, want %v", err, ErrNilFrame)
		}
	})
}

// buildStream 拼接 n 帧，并在帧间插入不含 0xCC 的随机短噪声。
func buildStream(tb testing.TB, n int, rng *rand.Rand) ([]byte, []Frame) {
	tb.Helper()
	want := make([]Frame, 0, n)
	var stream []byte
	for i := 0; i < n; i++ {
		f := makeFrame(i)
		wire, err := MarshalFrame(f)
		if err != nil {
			tb.Fatal(err)
		}
		for j := 0; j < rng.Intn(3); j++ {
			stream = append(stream, byte(rng.Intn(int(StartCode)))) // 0..203，绝不包含起始码 0xCC
		}
		stream = append(stream, wire...)
		want = append(want, *f)
	}
	return stream, want
}

func feedChunks(t *testing.T, stream []byte, rng *rand.Rand) []Frame {
	t.Helper()
	col := &Collector{}
	dec := NewDecoder(col.Handle)
	for pos := 0; pos < len(stream); {
		end := pos + 1 + rng.Intn(300)
		if end > len(stream) {
			end = len(stream)
		}
		if n, err := dec.Write(stream[pos:end]); err != nil || n != end-pos {
			t.Fatalf("write: n=%d err=%v", n, err)
		}
		pos = end
	}
	return col.Frames()
}
