package chblock_test

import (
	"bytes"
	"testing"

	ch "prescreen.local/ps-ae45395211/chblock"
)

func TestRowBinaryRoundTripAndByteFeeding(t *testing.T) {
	original := sampleBlock()
	schema := schemaFromBlock(original)
	data, err := ch.EncodeRowBinary(original)
	if err != nil {
		t.Fatalf("EncodeRowBinary: %v", err)
	}
	decoded := decodeRowBinaryEquivalent(t, data, schema)
	if decoded.Rows != 3 || len(decoded.Columns) != len(schema) {
		t.Fatalf("unexpected RowBinary shape rows=%d columns=%d", decoded.Rows, len(decoded.Columns))
	}
	for i, want := range original.Columns {
		got := decoded.Columns[i]
		if got.Name != want.Name || got.Type != want.Type {
			t.Fatalf("column %d metadata mismatch", i)
		}
		if !valuesEqual(got.Values, want.Values) {
			t.Fatalf("RowBinary column %s mismatch\ngot=%#v\nwant=%#v", want.Name, got.Values, want.Values)
		}
	}
	report, err := ch.ValidateRowBinary(bytes.NewReader(data), schema)
	if err != nil {
		t.Fatalf("ValidateRowBinary: %v", err)
	}
	if report.Rows != 3 || report.Columns != len(schema) {
		t.Fatalf("bad RowBinary report: %+v", report)
	}
}

func TestRowBinaryWithNamesAndTypesByteFeeding(t *testing.T) {
	original := sampleBlock()
	data, err := ch.EncodeRowBinaryWithNamesAndTypes(original)
	if err != nil {
		t.Fatalf("EncodeRowBinaryWithNamesAndTypes: %v", err)
	}
	plain, err := ch.DecodeRowBinaryWithNamesAndTypes(bytes.NewReader(data))
	if err != nil {
		t.Fatalf("plain decode: %v", err)
	}
	oneByte, err := ch.DecodeRowBinaryWithNamesAndTypes(&ch.OneByteReader{R: bytes.NewReader(data)})
	if err != nil {
		t.Fatalf("one-byte decode: %v", err)
	}
	if !blocksLogicallyEqual(plain, oneByte) {
		t.Fatalf("names/types byte feeding changed result")
	}
	if len(plain.Columns) != len(original.Columns) || plain.Rows != 3 {
		t.Fatalf("unexpected self-describing block: rows=%d cols=%d", plain.Rows, len(plain.Columns))
	}
}

func TestRowBinaryHugeArrayCountRejected(t *testing.T) {
	// One Array(UInt8) value with a declared count far above the budget limit.
	var w wireBuilder
	w.varuint(1 << 40)
	data := w.bytes()
	schema := []ch.ColumnSpec{{Name: "arr", Type: "Array(UInt8)"}}
	_, err := ch.DecodeRowBinary(bytes.NewReader(data), schema,
		ch.WithMaxArrayElements(1024),
		ch.WithMemoryBudget(1<<20),
		ch.WithReaderBufferSize(64),
	)
	expectCode(t, err, ch.CodeArrayCount)

	_, err = ch.DecodeRowBinary(&ch.OneByteReader{R: bytes.NewReader(data)}, schema,
		ch.WithMaxArrayElements(1024),
		ch.WithMemoryBudget(1<<20),
		ch.WithReaderBufferSize(64),
	)
	expectCode(t, err, ch.CodeArrayCount)
}

func TestRowBinaryTruncatedNestedArrayDoesNotPanic(t *testing.T) {
	schema := []ch.ColumnSpec{{Name: "nested", Type: "Array(Array(UInt32))"}}
	inputs := [][]byte{
		{0x01, 0x03},             // outer count 1, inner count 3 but no bytes
		{0x02, 0x01, 0x00},       // second outer array truncated
		{0x80, 0x80, 0x80, 0x80}, // incomplete VarUInt
	}
	for i, data := range inputs {
		_, err := ch.DecodeRowBinary(bytes.NewReader(data), schema)
		if err == nil {
			t.Fatalf("input %d expected error", i)
		}
	}
}

func blocksLogicallyEqual(a, b *ch.Block) bool {
	if a == nil || b == nil || a.Rows != b.Rows || len(a.Columns) != len(b.Columns) {
		return false
	}
	for i := range a.Columns {
		if a.Columns[i].Name != b.Columns[i].Name || a.Columns[i].Type != b.Columns[i].Type {
			return false
		}
		if !valuesEqual(a.Columns[i].Values, b.Columns[i].Values) {
			return false
		}
	}
	return true
}
