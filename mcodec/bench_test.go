package mcodec

import (
	"bytes"
	"testing"
)

func BenchmarkBinaryDecode(b *testing.B) {
	wire := buildBinaryFrame(b, 0x80, OpGetKQ, 12, 0xabcdef, 99,
		[]byte{0, 0, 0, 60}, []byte("cache:key"), []byte("payload"))
	// Repeat to form a representative multi-frame stream.
	stream := bytes.Repeat(wire, 1024)
	d := NewDecoder(Config{MaxFrameSize: 1 << 20})

	b.ReportAllocs()
	b.SetBytes(int64(len(wire)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if d.Buffered() == 0 {
			if _, err := d.Feed(stream); err != nil {
				b.Fatal(err)
			}
		}
		f, err := d.Next()
		if err != nil {
			b.Fatal(err)
		}
		if f.Binary.Opcode != OpGetKQ {
			b.Fatalf("bad opcode %d", f.Binary.Opcode)
		}
	}
}

func BenchmarkMetaDecode(b *testing.B) {
	wire := []byte("mg cache:key k v30 t100 O7 q\r\n")
	stream := bytes.Repeat(wire, 4096)
	d := NewDecoder(Config{MaxFrameSize: 1 << 20})

	b.ReportAllocs()
	b.SetBytes(int64(len(wire)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if d.Buffered() == 0 {
			if _, err := d.Feed(stream); err != nil {
				b.Fatal(err)
			}
		}
		f, err := d.Next()
		if err != nil {
			b.Fatal(err)
		}
		if string(f.Meta.Command) != "mg" {
			b.Fatal("bad command")
		}
	}
}

func BenchmarkBinaryEncode(b *testing.B) {
	frame := &BinaryFrame{
		Kind: KindRequest, Opcode: OpSet, VBucketID: 3, Opaque: 1,
		Extras: []byte{0, 0, 0, 60, 0, 0, 0, 0},
		Key:    []byte("cache:key"),
		Value:  []byte("payload"),
	}
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := EncodeBinary(frame, 0); err != nil {
			b.Fatal(err)
		}
	}
}
