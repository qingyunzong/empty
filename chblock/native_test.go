package chblock_test

import (
	"bytes"
	"testing"

	ch "prescreen.local/ps-ae45395211/chblock"
)

func TestNativeRoundTripAndByteFeedingEquivalence(t *testing.T) {
	original := sampleBlock()
	data, err := ch.EncodeNative(original)
	if err != nil {
		t.Fatalf("EncodeNative: %v", err)
	}
	if len(data) == 0 {
		t.Fatal("encoded Native block is empty")
	}
	decoded := decodeNativeEquivalent(t, data)
	if decoded.Rows != 3 || len(decoded.Columns) != len(original.Columns) {
		t.Fatalf("unexpected block shape rows=%d columns=%d", decoded.Rows, len(decoded.Columns))
	}
	for i, want := range original.Columns {
		got := decoded.Columns[i]
		if got.Name != want.Name || got.Type != want.Type || len(got.Values) != len(want.Values) {
			t.Fatalf("column %d metadata mismatch: %+v vs %+v", i, got, want)
		}
		if !valuesEqual(got.Values, want.Values) {
			t.Fatalf("column %s values mismatch\ngot=%#v\nwant=%#v", want.Name, got.Values, want.Values)
		}
	}
	report, err := ch.ValidateNative(bytes.NewReader(data))
	if err != nil {
		t.Fatalf("ValidateNative: %v", err)
	}
	if report.Rows != 3 || report.Columns != 7 {
		t.Fatalf("bad report: %+v", report)
	}
}

func TestNativeTCPBlockInfoRoundTrip(t *testing.T) {
	b := sampleBlock()
	b.Info = ch.BlockInfo{Present: true, Overflows: false, Bucket: -1}
	data, err := ch.EncodeNativeTCP(b)
	if err != nil {
		t.Fatalf("EncodeNativeTCP: %v", err)
	}
	decoded, err := ch.DecodeNativeTCP(bytes.NewReader(data))
	if err != nil {
		t.Fatalf("DecodeNativeTCP: %v", err)
	}
	if !decoded.Info.Present || decoded.Info.Bucket != -1 || decoded.Info.Overflows {
		t.Fatalf("BlockInfo mismatch: %+v", decoded.Info)
	}
	oneByte, err := ch.DecodeNativeTCP(&ch.OneByteReader{R: bytes.NewReader(data)})
	if err != nil {
		t.Fatalf("one-byte TCP decode: %v", err)
	}
	if decoded.Info.Bucket != oneByte.Info.Bucket || decoded.Rows != oneByte.Rows {
		t.Fatalf("byte feeding changed TCP result: %+v %+v", decoded.Info, oneByte.Info)
	}
}

func TestLowCardinalityWidthMismatchIsRejected(t *testing.T) {
	var w wireBuilder
	w.varuint(1).varuint(2)
	w.string("lc").string("LowCardinality(String)")
	w.u64(1)   // version
	w.u64(0)   // UInt8 index code
	w.u64(300) // dictionary larger than UInt8's 256 entries
	data := w.bytes()

	_, err := ch.DecodeNative(bytes.NewReader(data))
	expectCode(t, err, ch.CodeLowCardinalityWidth)

	_, err = ch.DecodeNative(&ch.OneByteReader{R: bytes.NewReader(data)})
	expectCode(t, err, ch.CodeLowCardinalityWidth)
}

func TestLowCardinalityIndexOutOfDictionaryRange(t *testing.T) {
	var w wireBuilder
	w.varuint(1).varuint(2)
	w.string("lc").string("LowCardinality(String)")
	w.u64(1)
	w.u64(0) // UInt8
	w.u64(2) // dictionary count
	w.string("a").string("b")
	w.u64(2) // index row count
	w.raw([]byte{0x00, 0x02})
	data := w.bytes()
	_, err := ch.DecodeNative(bytes.NewReader(data))
	expectCode(t, err, ch.CodeLowCardinalityIndex)
}

func TestLegacyLowCardinalityWidthMismatch(t *testing.T) {
	var w wireBuilder
	w.varuint(1).varuint(1)
	w.string("lc").string("LowCardinality(Int64)")
	w.u64(1)       // version
	w.varuint(1)   // index rows
	w.byte(1)      // actual index width
	w.byte(0)      // index
	w.varuint(300) // dictionary count exceeds UInt8 capacity
	data := w.bytes()
	_, err := ch.DecodeNative(bytes.NewReader(data), ch.WithLCDialect(ch.LCDialectLegacy))
	expectCode(t, err, ch.CodeLowCardinalityWidth)
}

func TestLegacyLowCardinalityRoundTrip(t *testing.T) {
	b := sampleBlock()
	b.Columns = []ch.Column{b.Columns[4]}
	data, err := ch.EncodeNative(b, ch.WithLCDialect(ch.LCDialectLegacy))
	if err != nil {
		t.Fatalf("legacy encode: %v", err)
	}
	decoded, err := ch.DecodeNative(bytes.NewReader(data), ch.WithLCDialect(ch.LCDialectLegacy))
	if err != nil {
		t.Fatalf("legacy decode: %v", err)
	}
	if len(decoded.Columns) != 1 || len(decoded.Columns[0].Dictionary) == 0 {
		t.Fatalf("legacy LC decode shape wrong: %+v", decoded.Columns)
	}
	want := b.Columns[0].Values
	got := decoded.Columns[0].Values
	if !valuesEqual(got, want) {
		t.Fatalf("legacy LC values mismatch got=%#v want=%#v", got, want)
	}
}

func TestArrayOffsetDecreaseRejected(t *testing.T) {
	var w wireBuilder
	w.varuint(1).varuint(3)
	w.string("arr").string("Array(UInt32)")
	w.u64(1).u64(0).u64(2) // non-monotonic cumulative offsets
	data := w.bytes()
	_, err := ch.DecodeNative(bytes.NewReader(data))
	expectCode(t, err, ch.CodeArrayOffset)

	_, err = ch.DecodeNative(&ch.OneByteReader{R: bytes.NewReader(data)})
	expectCode(t, err, ch.CodeArrayOffset)
}

func TestNestedArrayOffsetDecreaseRejected(t *testing.T) {
	var w wireBuilder
	w.varuint(1).varuint(2)
	w.string("nested").string("Array(Array(UInt32))")
	// Outer offsets: row 0 ends at 1, row 1 ends at 2.
	w.u64(1).u64(2)
	// Child Array(UInt32) has two array values (the outer elements); its
	// offsets must be non-decreasing but are [1, 0].
	w.u64(1).u64(0)
	data := w.bytes()
	_, err := ch.DecodeNative(bytes.NewReader(data))
	expectCode(t, err, ch.CodeArrayOffset)
}

func TestHugeDeclaredRowsRejectedBeforeSliceAllocation(t *testing.T) {
	data := nativeHeaderBytes(1, 1<<40)
	_, err := ch.DecodeNative(bytes.NewReader(data), ch.WithMaxRows(1024))
	expectCode(t, err, ch.CodeTooManyRows)

	// Even when MaxRows is permissive, the per-block budget must stop the
	// value-slice allocation after the column header is parsed.
	var w wireBuilder
	w.varuint(1).varuint(1 << 40)
	w.string("id").string("UInt64")
	budgetData := w.bytes()
	_, err = ch.DecodeNative(bytes.NewReader(budgetData),
		ch.WithMaxRows(1<<40),
		ch.WithMemoryBudget(4096),
		ch.WithReaderBufferSize(64),
	)
	expectCode(t, err, ch.CodeBudget)
}

func nativeHeaderBytes(columns, rows uint64) []byte {
	var b []byte
	b = ch.AppendVarUInt(b, columns)
	b = ch.AppendVarUInt(b, rows)
	return b
}
