package chblock_test

import (
	"bytes"
	"encoding/binary"
	"reflect"
	"testing"

	ch "prescreen.local/ps-ae45395211/chblock"
)

func sampleBlock() *ch.Block {
	return &ch.Block{
		Format: ch.FormatNative,
		Rows:   3,
		Columns: []ch.Column{
			{
				Name: "id", Type: "UInt64", Rows: 3,
				Values: []ch.Value{
					{Kind: ch.ValueUInt, U: 1},
					{Kind: ch.ValueUInt, U: 2},
					{Kind: ch.ValueUInt, U: 3},
				},
			},
			{
				Name: "name", Type: "String", Rows: 3,
				Values: []ch.Value{
					{Kind: ch.ValueText, Text: "foo"},
					{Kind: ch.ValueText, Text: "bar"},
					{Kind: ch.ValueText, Text: "baz"},
				},
			},
			{
				Name: "tags", Type: "Array(String)", Rows: 3,
				Values: []ch.Value{
					{Kind: ch.ValueArray, Array: []ch.Value{{Kind: ch.ValueText, Text: "a"}, {Kind: ch.ValueText, Text: "b"}}},
					{Kind: ch.ValueArray, Array: []ch.Value{}},
					{Kind: ch.ValueArray, Array: []ch.Value{{Kind: ch.ValueText, Text: "c"}}},
				},
			},
			{
				Name: "nested", Type: "Array(Array(UInt32))", Rows: 3,
				Values: []ch.Value{
					{Kind: ch.ValueArray, Array: []ch.Value{
						{Kind: ch.ValueArray, Array: []ch.Value{{Kind: ch.ValueUInt, U: 1}, {Kind: ch.ValueUInt, U: 2}}},
						{Kind: ch.ValueArray, Array: []ch.Value{{Kind: ch.ValueUInt, U: 3}}},
					}},
					{Kind: ch.ValueArray, Array: []ch.Value{
						{Kind: ch.ValueArray, Array: []ch.Value{}},
					}},
					{Kind: ch.ValueArray, Array: []ch.Value{
						{Kind: ch.ValueArray, Array: []ch.Value{{Kind: ch.ValueUInt, U: 4}}},
					}},
				},
			},
			{
				Name: "lc_name", Type: "LowCardinality(String)", Rows: 3,
				Values: []ch.Value{
					{Kind: ch.ValueText, Text: "foo"},
					{Kind: ch.ValueText, Text: "bar"},
					{Kind: ch.ValueText, Text: "foo"},
				},
			},
			{
				Name: "maybe_name", Type: "Nullable(String)", Rows: 3,
				Values: []ch.Value{
					{Kind: ch.ValueText, Text: "x"},
					{Kind: ch.ValueNull, Null: true},
					{Kind: ch.ValueText, Text: "y"},
				},
			},
			{
				Name: "fixed", Type: "FixedString(4)", Rows: 3,
				Values: []ch.Value{
					{Kind: ch.ValueBytes, Raw: []byte("abcd")},
					{Kind: ch.ValueBytes, Raw: []byte("efgh")},
					{Kind: ch.ValueBytes, Raw: []byte("ijkl")},
				},
			},
		},
	}
}

func schemaFromBlock(b *ch.Block) []ch.ColumnSpec {
	schema := make([]ch.ColumnSpec, len(b.Columns))
	for i, col := range b.Columns {
		schema[i] = ch.ColumnSpec{Name: col.Name, Type: col.Type}
	}
	return schema
}

func decodeNativeEquivalent(t *testing.T, data []byte, opts ...ch.Option) *ch.Block {
	t.Helper()
	plain, err := ch.DecodeNative(bytes.NewReader(data), opts...)
	if err != nil {
		t.Fatalf("plain DecodeNative failed: %v", err)
	}
	oneByte, err := ch.DecodeNative(&ch.OneByteReader{R: bytes.NewReader(data)}, opts...)
	if err != nil {
		t.Fatalf("one-byte DecodeNative failed: %v", err)
	}
	if !reflect.DeepEqual(plain, oneByte) {
		t.Fatalf("one-byte feed differs from bulk decode\nplain=%#v\none=%#v", plain, oneByte)
	}
	for _, size := range []int{2, 3, 7, 64} {
		chunked, err := ch.DecodeNative(&ch.ChunkReader{R: bytes.NewReader(data), ChunkSize: size}, opts...)
		if err != nil {
			t.Fatalf("chunk size %d decode failed: %v", size, err)
		}
		if !reflect.DeepEqual(plain, chunked) {
			t.Fatalf("chunk size %d feed differs from bulk decode", size)
		}
	}
	return plain
}

func decodeRowBinaryEquivalent(t *testing.T, data []byte, schema []ch.ColumnSpec, opts ...ch.Option) *ch.Block {
	t.Helper()
	plain, err := ch.DecodeRowBinary(bytes.NewReader(data), schema, opts...)
	if err != nil {
		t.Fatalf("plain DecodeRowBinary failed: %v", err)
	}
	oneByte, err := ch.DecodeRowBinary(&ch.OneByteReader{R: bytes.NewReader(data)}, schema, opts...)
	if err != nil {
		t.Fatalf("one-byte DecodeRowBinary failed: %v", err)
	}
	if !reflect.DeepEqual(plain, oneByte) {
		t.Fatalf("RowBinary one-byte feed differs\nplain=%#v\none=%#v", plain, oneByte)
	}
	return plain
}

type wireBuilder struct {
	buf bytes.Buffer
}

func (w *wireBuilder) varuint(v uint64) *wireBuilder {
	var encoded [10]byte
	n := binary.PutUvarint(encoded[:], v)
	w.buf.Write(encoded[:n])
	return w
}

func (w *wireBuilder) u64(v uint64) *wireBuilder {
	var encoded [8]byte
	binary.LittleEndian.PutUint64(encoded[:], v)
	w.buf.Write(encoded[:])
	return w
}

func (w *wireBuilder) u32(v uint32) *wireBuilder {
	var encoded [4]byte
	binary.LittleEndian.PutUint32(encoded[:], v)
	w.buf.Write(encoded[:])
	return w
}

func (w *wireBuilder) u16(v uint16) *wireBuilder {
	var encoded [2]byte
	binary.LittleEndian.PutUint16(encoded[:], v)
	w.buf.Write(encoded[:])
	return w
}

func (w *wireBuilder) byte(v byte) *wireBuilder {
	w.buf.WriteByte(v)
	return w
}

func (w *wireBuilder) string(s string) *wireBuilder {
	w.varuint(uint64(len(s)))
	w.buf.WriteString(s)
	return w
}

func (w *wireBuilder) raw(p []byte) *wireBuilder {
	w.buf.Write(p)
	return w
}

func (w *wireBuilder) bytes() []byte { return w.buf.Bytes() }

func expectCode(t *testing.T, err error, code ch.Code) {
	t.Helper()
	if err == nil {
		t.Fatalf("expected error code %s, got nil", code)
	}
	if !ch.IsCode(err, code) {
		var pe *ch.ProtocolError
		if asProtocol(err, &pe) {
			t.Fatalf("expected code %s, got %s: %v", code, pe.Code, err)
		}
		t.Fatalf("expected protocol code %s, got %T: %v", code, err, err)
	}
}

func asProtocol(err error, target **ch.ProtocolError) bool {
	for err != nil {
		if pe, ok := err.(*ch.ProtocolError); ok {
			*target = pe
			return true
		}
		type unwrapper interface{ Unwrap() error }
		u, ok := err.(unwrapper)
		if !ok {
			return false
		}
		err = u.Unwrap()
	}
	return false
}
