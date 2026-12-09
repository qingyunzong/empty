package zcl

import (
	"errors"
	"io"
	"testing"
)

func sampleSubElements() []SubElement {
	return []SubElement{
		{Tag: OTATagUpgradeImage, Data: []byte{0xde, 0xad, 0xbe, 0xef}},
		{Tag: OTATagECDSASignature, Data: make([]byte, 64)},
		{Tag: 0x0099, Data: []byte{1, 2, 3}}, // unknown tag must still parse
	}
}

func TestSubElementRoundtrip(t *testing.T) {
	w := NewWriter(0)
	if err := EncodeSubElements(w, sampleSubElements()); err != nil {
		t.Fatalf("encode: %v", err)
	}
	raw := w.Bytes()
	got, err := DecodeSubElements(raw)
	if err != nil {
		t.Fatalf("decode: %v", err)
	}
	if len(got) != len(sampleSubElements()) {
		t.Fatalf("count = %d, want %d", len(got), 3)
	}
	for i := range got {
		want := sampleSubElements()[i]
		if got[i].Tag != want.Tag || got[i].Length != uint32(len(want.Data)) ||
			!bytesEqual(got[i].Data, want.Data) {
			t.Fatalf("element %d mismatch: %#v vs %#v", i, got[i], want)
		}
	}
}

func TestSubElementStreamCursor(t *testing.T) {
	w := NewWriter(0)
	want := sampleSubElements()
	if err := EncodeSubElements(w, want); err != nil {
		t.Fatal(err)
	}
	stream := NewSubElementStream(w.Bytes())
	var seen int
	for {
		el, err := stream.Next()
		if errors.Is(err, io.EOF) {
			break
		}
		if err != nil {
			t.Fatalf("Next: %v", err)
		}
		if el.Tag != want[seen].Tag {
			t.Fatalf("tag %d mismatch", seen)
		}
		seen++
	}
	if seen != len(want) || stream.Pos() != len(w.Bytes()) {
		t.Fatalf("stream consumed %d records, pos %d", seen, stream.Pos())
	}
	if _, err := stream.Next(); !errors.Is(err, io.EOF) {
		t.Fatalf("exhausted stream: want io.EOF, got %v", err)
	}
}

func TestSubElementTruncation(t *testing.T) {
	w := NewWriter(0)
	_ = EncodeSubElements(w, sampleSubElements())
	raw := w.Bytes()
	// A strict prefix that ends mid-record must fail rather than panic or
	// silently truncate. Prefixes that land exactly on a record boundary are
	// valid and must decode the corresponding number of whole records.
	for i := 1; i < len(raw); i++ {
		elements, err := DecodeSubElements(raw[:i])
		if err != nil {
			continue
		}
		consumed := 0
		for _, el := range elements {
			consumed += subElementHeaderLen + len(el.Data)
		}
		if consumed != i {
			t.Fatalf("prefix %d decoded but only consumed %d bytes", i, consumed)
		}
	}
}

func TestSubElementOffsetOverrun(t *testing.T) {
	// Header claims a 100-byte payload but none is present.
	bad := []byte{0x00, 0x00, 0x64, 0x00, 0x00, 0x00}
	if _, err := DecodeSubElements(bad); !errors.Is(err, ErrOffset) {
		t.Fatalf("overrun: want ErrOffset, got %v", err)
	}
	if _, _, err := DecodeSubElement(bad); !errors.Is(err, ErrLength) {
		t.Fatalf("single overrun: want ErrLength, got %v", err)
	}
	// Half-header must be a clean truncation.
	if _, err := DecodeSubElements(bad[:3]); !errors.Is(err, ErrTruncated) {
		t.Fatalf("half header: want ErrTruncated, got %v", err)
	}
}

func TestSubElementMaxLengthNoWrap(t *testing.T) {
	// A maximum uint32 length must be rejected by bounds, never wrap to a
	// small positive offset. Use a payload larger than the 6-byte header.
	bad := make([]byte, 10)
	bad[0], bad[1] = 0x04, 0x00
	bad[2], bad[3], bad[4], bad[5] = 0xff, 0xff, 0xff, 0xff
	_, err := DecodeSubElements(bad)
	if !errors.Is(err, ErrOffset) && !errors.Is(err, ErrLength) {
		t.Fatalf("max length: want offset/length error, got %v", err)
	}
}

func TestEncodeSubElementLengthMismatch(t *testing.T) {
	w := NewWriter(0)
	bad := SubElement{Tag: 1, Length: 9, Data: []byte{1, 2}}
	if err := EncodeSubElement(w, bad); !errors.Is(err, ErrLength) {
		t.Fatalf("length mismatch: want ErrLength, got %v", err)
	}
}
