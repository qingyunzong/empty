package mbus

import (
	"bytes"
	"errors"
	"testing"
)

func TestRecordParsing(t *testing.T) {
	userData := []byte{0x03, 0x13, 0xDE, 0xAD, 0xBE, 0x0F, 0x00}
	payload := append([]byte{0x53, 0x01}, userData...)
	recs, err := ParseRecords(payload)
	if err != nil {
		t.Fatalf("parse records: %v", err)
	}
	if len(recs) != 2 {
		t.Fatalf("want data record + stop record, got %d", len(recs))
	}
	r := recs[0]
	if r.DIF != 0x03 || r.VIF != 0x13 || len(r.Data) != 3 ||
		!bytes.Equal(r.Data, []byte{0xDE, 0xAD, 0xBE}) {
		t.Fatalf("record fields wrong: %+v", r)
	}
	if recs[1].DIF != 0x0F || recs[1].VIF != 0x00 {
		t.Fatalf("stop record wrong: %+v", recs[1])
	}
}

func TestRecordExtensionChains(t *testing.T) {
	userData := []byte{
		0x82, 0xC0, 0x00, // DIF + 2 DIFE; last DIFE ends the chain
		0x83, 0x13, // VIF + 1 VIFE (VIF continuation ends with 0x13)
		0x01, 0x02,
		0x0F, 0x00,
	}
	payload := append([]byte{0x53, 0x01}, userData...)
	recs, err := ParseRecords(payload)
	if err != nil {
		t.Fatalf("parse: %v", err)
	}
	r := recs[0]
	if len(r.DIFExt) != 2 || len(r.VIFExt) != 1 || len(r.Data) != 2 {
		t.Fatalf("extension/value lengths wrong: %+v", r)
	}

	// Secondary VIF (0x7F) followed by an ASCII VIF (0x7C) with explicit length.
	userData2 := []byte{0x02, 0x7F, 0x7C, 0x03, 'A', 'B', 'C', 0x0F, 0x00}
	payload2 := append([]byte{0x53, 0x01}, userData2...)
	recs2, err := ParseRecords(payload2)
	if err != nil {
		t.Fatalf("secondary VIF parse: %v", err)
	}
	r2 := recs2[0]
	if !r2.Secondary || r2.VIF != 0x7C || len(r2.Data) != 3 ||
		string(r2.Data) != "ABC" {
		t.Fatalf("secondary/ascii record wrong: %+v", r2)
	}
}

func TestRecordBoundaryAttacks(t *testing.T) {
	base := []byte{0x53, 0x01}

	cases := []struct {
		name string
		data []byte
		want error
	}{
		{"endless DIF chain", repeat(0x80, 12), ErrDIFChain},
		{"endless VIF chain", append([]byte{0x04}, repeat(0x80, 12)...), ErrVIFChain},
		{"value runs past payload", []byte{0x04, 0x06, 0x01, 0x02}, ErrValueOverflow},
		{"special DIF length overflow", []byte{0x0F, 0x10, 0x00, 0x00}, ErrValueOverflow},
		{"ascii VIF length overflow", []byte{0x01, 0x7C, 0x05, 0x41}, ErrValueOverflow},
		{"reserved DIF code", []byte{0x07, 0x00}, ErrDIFChain},
		{"truncated secondary VIF", []byte{0x04, 0x7F}, ErrVIFChain},
		{"truncated DIF at boundary", []byte{0x84}, ErrDIFChain},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			_, err := ParseRecords(append(append([]byte{}, base...), tc.data...))
			if !errors.Is(err, tc.want) {
				t.Fatalf("want %v, got %v", tc.want, err)
			}
		})
	}
}

func TestEagerRecordParsingError(t *testing.T) {
	userData := repeat(0x80, 12) // unbounded DIF chain inside an otherwise valid frame
	payload := append([]byte{0x53, 0x01}, userData...)
	raw, err := MarshalFrame(FrameLong, payload)
	if err != nil {
		t.Fatal(err)
	}
	d := NewDecoder(WithRecordParsing(), WithFrameHandler(func(f *Frame) {
		if !errors.Is(f.RecordParseError(), ErrDIFChain) {
			t.Fatalf("want record error on frame, got %v", f.RecordParseError())
		}
	}))
	if _, err := d.Write(raw); err != nil {
		t.Fatal(err)
	}
}
