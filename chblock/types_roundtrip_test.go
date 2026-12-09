package chblock_test

import (
	"bytes"
	"testing"

	ch "prescreen.local/ps-ae45395211/chblock"
)

func TestSupportedTypesNativeAndRowBinaryRoundTrip(t *testing.T) {
	original := &ch.Block{
		Format: ch.FormatNative,
		Rows:   3,
		Columns: []ch.Column{
			{Name: "u8", Type: "UInt8", Values: []ch.Value{{Kind: ch.ValueUInt, U: 1}, {Kind: ch.ValueUInt, U: 2}, {Kind: ch.ValueUInt, U: 255}}},
			{Name: "i16", Type: "Int16", Values: []ch.Value{{Kind: ch.ValueInt, I: -1}, {Kind: ch.ValueInt, I: 32767}, {Kind: ch.ValueInt, I: -32768}}},
			{Name: "i32", Type: "Int32", Values: []ch.Value{{Kind: ch.ValueInt, I: -1}, {Kind: ch.ValueInt, I: 100}, {Kind: ch.ValueInt, I: -2}}},
			{Name: "i64", Type: "Int64", Values: []ch.Value{{Kind: ch.ValueInt, I: -1}, {Kind: ch.ValueInt, I: 1 << 40}, {Kind: ch.ValueInt, I: -1 << 40}}},
			{Name: "f32", Type: "Float32", Values: []ch.Value{{Kind: ch.ValueFloat, F: 1.25}, {Kind: ch.ValueFloat, F: -2.5}, {Kind: ch.ValueFloat, F: 0}}},
			{Name: "f64", Type: "Float64", Values: []ch.Value{{Kind: ch.ValueFloat, F: 1.5}, {Kind: ch.ValueFloat, F: mathPi()}, {Kind: ch.ValueFloat, F: -0.25}}},
			{Name: "u128", Type: "UInt128", Values: []ch.Value{
				{Kind: ch.ValueBytes, Raw: []byte{1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
				{Kind: ch.ValueBytes, Raw: []byte{2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
				{Kind: ch.ValueBytes, Raw: make([]byte, 16)},
			}},
			{Name: "opt_i", Type: "Nullable(Int32)", Values: []ch.Value{
				{Kind: ch.ValueInt, I: 7},
				{Kind: ch.ValueNull, Null: true},
				{Kind: ch.ValueInt, I: -9},
			}},
			{Name: "t", Type: "Tuple(UInt8,String)", Values: []ch.Value{
				{Kind: ch.ValueTuple, Tuple: []ch.Value{{Kind: ch.ValueUInt, U: 1}, {Kind: ch.ValueText, Text: "a"}}},
				{Kind: ch.ValueTuple, Tuple: []ch.Value{{Kind: ch.ValueUInt, U: 2}, {Kind: ch.ValueText, Text: "bb"}}},
				{Kind: ch.ValueTuple, Tuple: []ch.Value{{Kind: ch.ValueUInt, U: 3}, {Kind: ch.ValueText, Text: "ccc"}}},
			}},
			{Name: "m", Type: "Map(String,UInt32)", Values: []ch.Value{
				{Kind: ch.ValueMap, Map: []ch.MapEntry{{Key: ch.Value{Kind: ch.ValueText, Text: "a"}, Value: ch.Value{Kind: ch.ValueUInt, U: 1}}}},
				{Kind: ch.ValueMap, Map: []ch.MapEntry{}},
				{Kind: ch.ValueMap, Map: []ch.MapEntry{
					{Key: ch.Value{Kind: ch.ValueText, Text: "x"}, Value: ch.Value{Kind: ch.ValueUInt, U: 10}},
					{Key: ch.Value{Kind: ch.ValueText, Text: "y"}, Value: ch.Value{Kind: ch.ValueUInt, U: 20}},
				}},
			}},
		},
	}

	nativeData, err := ch.EncodeNative(original)
	if err != nil {
		t.Fatalf("EncodeNative complex: %v", err)
	}
	decodedNative := decodeNativeEquivalent(t, nativeData)
	if !blocksLogicallyEqual(decodedNative, original) {
		t.Fatalf("Native complex round trip mismatch\n%s", diffBlocks(decodedNative, original))
	}

	schema := schemaFromBlock(original)
	rowData, err := ch.EncodeRowBinary(original)
	if err != nil {
		t.Fatalf("EncodeRowBinary complex: %v", err)
	}
	decodedRow := decodeRowBinaryEquivalent(t, rowData, schema)
	if !blocksLogicallyEqual(decodedRow, original) {
		t.Fatalf("RowBinary complex round trip mismatch\n%s", diffBlocks(decodedRow, original))
	}

	headerData, err := ch.EncodeRowBinaryWithNamesAndTypes(original)
	if err != nil {
		t.Fatalf("EncodeRowBinaryWithNamesAndTypes complex: %v", err)
	}
	decodedHeader, err := ch.DecodeRowBinaryWithNamesAndTypes(bytes.NewReader(headerData))
	if err != nil {
		t.Fatalf("DecodeRowBinaryWithNamesAndTypes complex: %v", err)
	}
	if !blocksLogicallyEqual(decodedHeader, original) {
		t.Fatalf("NamesAndTypes complex round trip mismatch")
	}
}

func mathPi() float64 { return 3.141592653589793 }
