package msgpack

import (
	"errors"
	"io"
	"math"
	"math/rand"
	"testing"
	"time"
)

func sampleValues() []Value {
	ts := time.Date(2026, 12, 12, 3, 4, 5, 678000000, time.UTC)
	return []Value{
		NilValue(),
		BoolValue(true),
		BoolValue(false),
		IntValue(0),
		IntValue(127),
		IntValue(-1),
		IntValue(-33),
		IntValue(math.MaxInt64),
		IntValue(math.MinInt64),
		UintValue(0),
		UintValue(math.MaxUint64),
		FloatValue(3.141592653589793),
		StringValue(""),
		StringValue("hello 边缘总线"),
		BinaryValue([]byte{0, 1, 2, 255}),
		ArrayValue(IntValue(1), StringValue("x"), NilValue()),
		MapValue(
			KV(StringValue("id"), IntValue(42)),
			KV(StringValue("ok"), BoolValue(true)),
		),
		ExtValue(7, []byte{0xde, 0xad}),
		TimestampValue(ts),
		MapValue(
			KV(StringValue("nested"), ArrayValue(IntValue(1), IntValue(2), IntValue(3))),
			KV(StringValue("bin"), BinaryValue(make([]byte, 300))),
		),
	}
}

func TestRoundTrip(t *testing.T) {
	for _, v := range sampleValues() {
		raw, err := Marshal(v)
		if err != nil {
			t.Fatalf("marshal %v: %v", v.Kind, err)
		}
		got, n, err := Decode(raw)
		if err != nil {
			t.Fatalf("decode %v: %v", v.Kind, err)
		}
		if n != len(raw) {
			t.Fatalf("consumed %d of %d bytes for %v", n, len(raw), v.Kind)
		}
		if !got.Equal(v) {
			t.Fatalf("roundtrip mismatch:\n want %#v\n got  %#v", v, got)
		}
	}
}

func TestTimestampForms(t *testing.T) {
	cases := []time.Time{
		time.Unix(0, 0),
		time.Unix(math.MaxUint32, 0),
		time.Unix(1<<34, 500),
		time.Unix(math.MaxInt64, 999999999),
	}
	for _, ts := range cases {
		raw, err := Marshal(TimestampValue(ts))
		if err != nil {
			t.Fatal(err)
		}
		got, _, err := Decode(raw)
		if err != nil {
			t.Fatalf("timestamp %v: %v", ts, err)
		}
		if got.Kind != KindTimestamp || !got.Timestamp.Equal(ts.UTC()) {
			t.Fatalf("timestamp mismatch want %v got %v", ts.UTC(), got.Timestamp)
		}
	}
}

// malformedCorpus 汇总所有必须被明确拒绝、且绝不允许 panic 的输入。
func malformedCorpus() [][]byte {
	return [][]byte{
		{0xc1},                         // 保留字节
		{0x82, 0x01},                   // fixmap 声称 2 对，只有 1 个值
		{0x93, 0x01},                   // fixarray 声称 3 个，只有 1 个
		{0xdb, 0x00, 0x01, 0x00, 0x00}, // str32 声明 65536，无 payload
		{0xc6, 0x00, 0x01, 0x00, 0x00}, // bin32 越界
		{0xda, 0xff, 0xff},             // str16 声明 65535，空缓冲
		{0xc5, 0x10, 0x00},             // bin16 长度 4096 仅 1 字节
		{0xdd, 0xff, 0xff, 0xff, 0xff}, // array32 巨型声明
		{0xdf, 0x7f, 0xff, 0xff, 0xff}, // map32 巨型声明（乘法会溢出）
		{0xd4, 0x05},                   // fixext1 缺 payload
		{0xd5, 0x05, 0x01},             // fixext2 payload 仅 1 字节
		{0xd8, 0x05},                   // fixext16 缺 16 字节
		{0xc7, 0x03, 0xff},             // ext8 声明 3 字节，无 payload
		{0xd7, 0xff, 0xff, 0xff, 0xff, 0, 0, 0, 0, 0}, // timestamp 8B nsec 非法
		{0xc7, 0x02, 0xff, 0x00, 0x00},                // 自定义 ext 长度不符
		{0xcb, 0x00},                                  // float64 截断
		{0xcf, 0x01, 0x02},                            // uint64 截断
		{0x91},                                        // fixarray 空内容
		{},                                            // 空输入
	}
}

func TestRejectMalformed(t *testing.T) {
	for i, raw := range malformedCorpus() {
		func() {
			defer func() {
				if r := recover(); r != nil {
					t.Fatalf("case %d panicked: %v", i, r)
				}
			}()
			_, _, err := Decode(raw)
			if err == nil {
				t.Fatalf("case %d expected error, got acceptance: % x", i, raw)
			}
			if errors.Is(err, errShort) {
				t.Fatalf("case %d internal error escaped: %v", i, err)
			}
		}()
	}
}

func TestInvalidTimestampPayloads(t *testing.T) {
	for _, n := range []int{0, 1, 3, 5, 7, 9, 11, 13} {
		raw := []byte{0xc7, byte(n), 0xff}
		raw = append(raw, make([]byte, n)...)
		if n >= 4 {
			raw[3] = 0xff // 尽量制造非法 nsec
		}
		_, _, err := Decode(raw)
		if err == nil {
			t.Fatalf("timestamp length %d accepted", n)
		}
	}
	bad := []byte{0xd7, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00}
	if _, _, err := Decode(bad); err == nil {
		t.Fatal("invalid 8-byte timestamp accepted")
	}
}

func splitBytes(wire []byte, mode string, seed int64) [][]byte {
	rng := rand.New(rand.NewSource(seed))
	var chunks [][]byte
	switch mode {
	case "whole":
		return [][]byte{wire}
	case "byte":
		for _, b := range wire {
			chunks = append(chunks, []byte{b})
		}
	case "random":
		for len(wire) > 0 {
			k := 1 + rng.Intn(7)
			if k > len(wire) {
				k = len(wire)
			}
			chunks = append(chunks, wire[:k])
			wire = wire[k:]
		}
	}
	return chunks
}

func feedAndCollect(t *testing.T, wire []byte, mode string) []Value {
	t.Helper()
	sd := NewStreamDecoder()
	var got []Value
	for _, chunk := range splitBytes(wire, mode, 1) {
		if err := sd.Feed(chunk); err != nil {
			t.Fatalf("feed (%s): %v", mode, err)
		}
		for {
			v, err := sd.Next()
			if errors.Is(err, ErrIncomplete) {
				break
			}
			if err != nil {
				t.Fatalf("next (%s): %v", mode, err)
			}
			got = append(got, v)
		}
	}
	return got
}

type chunkReader struct {
	chunks [][]byte
}

func (r *chunkReader) Read(p []byte) (int, error) {
	if len(r.chunks) == 0 {
		return 0, io.EOF
	}
	n := copy(p, r.chunks[0])
	r.chunks[0] = r.chunks[0][n:]
	if len(r.chunks[0]) == 0 {
		r.chunks = r.chunks[1:]
	}
	return n, nil
}

var _ io.Reader = (*chunkReader)(nil)
