package zcl

import (
	"errors"
	"testing"
)

func sampleReports() []AttributeReport {
	return []AttributeReport{
		{AttributeID: 0x0010, DataType: TypeUint16, Value: uint64(0x1234)},
		{AttributeID: 0x0011, DataType: TypeBoolean, Value: true},
		{AttributeID: 0x0012, DataType: TypeInt8, Value: int64(-5)},
		{AttributeID: 0x0013, DataType: TypeCharString,
			Value: CharString{Data: "on"}},
		{AttributeID: 0x0014, DataType: TypeNoData, Value: nil},
	}
}

func TestReportArrayRoundtrip(t *testing.T) {
	w := NewWriter(0)
	if err := EncodeAttributeReports(w, sampleReports()); err != nil {
		t.Fatalf("encode: %v", err)
	}
	raw := w.Bytes()
	decoded, err := DecodeAttributeReports(raw)
	if err != nil {
		t.Fatalf("decode: %v", err)
	}
	if !reflectReports(decoded, sampleReports()) {
		t.Fatalf("report roundtrip mismatch:\n got %#v\nwant %#v", decoded, sampleReports())
	}
	// Re-encode must be byte-identical.
	w2 := NewWriter(0)
	if err := EncodeAttributeReports(w2, decoded); err != nil {
		t.Fatalf("re-encode: %v", err)
	}
	if !bytesEqual(w2.Bytes(), raw) {
		t.Fatal("report re-encode differs")
	}
}

func TestReportSinglePrefixTruncation(t *testing.T) {
	w := NewWriter(0)
	if err := EncodeAttributeReport(w,
		AttributeReport{AttributeID: 1, DataType: TypeUint32, Value: uint64(42)}); err != nil {
		t.Fatal(err)
	}
	raw := w.Bytes()
	for i := 1; i < len(raw); i++ {
		if _, _, err := DecodeAttributeReport(raw[:i]); !errors.Is(err, ErrTruncated) {
			t.Fatalf("prefix %d: want ErrTruncated, got %v", i, err)
		}
	}
}

func TestReportTypeLengthMismatch(t *testing.T) {
	// uint32 attribute but only two value bytes follow.
	bad := []byte{0x10, 0x00, 0x23, 0xaa, 0xbb}
	if _, err := DecodeAttributeReports(bad); !errors.Is(err, ErrTruncated) {
		t.Fatalf("underrun: want ErrTruncated, got %v", err)
	}
	// Octet string overstates its length.
	bad2 := []byte{0x10, 0x00, 0x41, 0x05, 'a', 'b'}
	if _, err := DecodeAttributeReports(bad2); !errors.Is(err, ErrTruncated) {
		t.Fatalf("string overrun: want ErrTruncated, got %v", err)
	}
	// Unknown data type.
	bad3 := []byte{0x10, 0x00, 0x77}
	if _, err := DecodeAttributeReports(bad3); !errors.Is(err, ErrUnknownType) {
		t.Fatalf("unknown type: want ErrUnknownType, got %v", err)
	}
	// A clean record plus a stray trailing byte must be rejected.
	w := NewWriter(0)
	_ = EncodeAttributeReport(w,
		AttributeReport{AttributeID: 1, DataType: TypeUint8, Value: uint64(1)})
	trailing := append(w.Bytes(), 0x00)
	if _, err := DecodeAttributeReports(trailing); err == nil {
		t.Fatal("trailing byte unexpectedly accepted")
	}
}

func reflectReports(a, b []AttributeReport) bool {
	if len(a) != len(b) {
		return false
	}
	for i := range a {
		if a[i].AttributeID != b[i].AttributeID || a[i].DataType != b[i].DataType {
			return false
		}
		if !valueEqual(a[i].Value, b[i].Value) {
			return false
		}
	}
	return true
}
