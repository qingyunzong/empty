package binlog

import (
	"encoding/binary"
	"testing"
)

func TestAllCommonColumnTypes(t *testing.T) {
	columns := []testColumn{
		{typ: MYSQL_TYPE_TINY},
		{typ: MYSQL_TYPE_SHORT},
		{typ: MYSQL_TYPE_LONG},
		{typ: MYSQL_TYPE_LONGLONG},
		{typ: MYSQL_TYPE_FLOAT, meta: []byte{4}},
		{typ: MYSQL_TYPE_DOUBLE, meta: []byte{8}},
		{typ: MYSQL_TYPE_YEAR},
		{typ: MYSQL_TYPE_INT24},
		{typ: MYSQL_TYPE_DATE},
		{typ: MYSQL_TYPE_TIME},
		{typ: MYSQL_TYPE_DATETIME},
		{typ: MYSQL_TYPE_TIMESTAMP},
		{typ: MYSQL_TYPE_VARCHAR, meta: []byte{20, 0}},
		{typ: MYSQL_TYPE_VAR_STRING, meta: []byte{20, 0}},
		{typ: MYSQL_TYPE_STRING, meta: []byte{254, 20}},
		{typ: MYSQL_TYPE_BIT, meta: []byte{1, 1}},
		{typ: MYSQL_TYPE_TIMESTAMP2, meta: []byte{3}},
		{typ: MYSQL_TYPE_DATETIME2, meta: []byte{6}},
		{typ: MYSQL_TYPE_TIME2, meta: []byte{0}},
		{typ: MYSQL_TYPE_NEWDECIMAL, meta: []byte{10, 2}},
		{typ: MYSQL_TYPE_ENUM, meta: []byte{247, 1}},
		{typ: MYSQL_TYPE_SET, meta: []byte{248, 1}},
		{typ: MYSQL_TYPE_TINY_BLOB, meta: []byte{1}},
		{typ: MYSQL_TYPE_BLOB, meta: []byte{2}},
		{typ: MYSQL_TYPE_JSON, meta: []byte{4}},
		{typ: MYSQL_TYPE_GEOMETRY, meta: []byte{4}},
	}
	var values []byte
	for _, n := range []int{1, 2, 4, 8, 4, 8, 1, 3, 3, 3, 8, 4} {
		values = append(values, make([]byte, n)...)
	}
	values = append(values, 3, 'a', 'b', 'c')   // VARCHAR
	values = append(values, 3, 'd', 'e', 'f')   // VAR_STRING
	values = append(values, 3, 'g', 'h', 'i')   // STRING
	values = append(values, 0x01, 0x02)         // BIT(9)
	values = append(values, make([]byte, 6)...) // TIMESTAMP2(3)
	values = append(values, make([]byte, 8)...) // DATETIME2(6)
	values = append(values, make([]byte, 3)...) // TIME2
	values = append(values, make([]byte, 5)...) // DECIMAL(10,2)
	values = append(values, 1)                  // ENUM
	values = append(values, 2)                  // SET
	values = append(values, 1, 't')             // TINY_BLOB
	values = append(values, 2, 0, 'b', 'b')     // BLOB
	values = append(values, 1, 0, 0, 0, 'j')    // JSON
	values = append(values, 1, 0, 0, 0, 'g')    // GEOMETRY

	bitmapLen := (len(columns) + 7) / 8
	present := make([]byte, bitmapLen)
	for i := range columns {
		present[i/8] |= 1 << uint(i%8)
	}
	nulls := make([]byte, bitmapLen)

	s := newTestStream(4, true)
	addFormatDescription(s, 40)
	addTableMap(s, 5, columns)
	addRows(s, 5, RowsWrite, RowsV2, len(columns), present, nil,
		rowImage(nulls, values))

	events, err := decodeStream(t, s.buf)
	if err != nil {
		t.Fatalf("decode: %v", err)
	}
	rows := events[2].(*RowsEvent)
	if len(rows.Rows) != 1 || len(rows.Rows[0].Columns) != len(columns) {
		t.Fatalf("rows = %+v", rows.Rows)
	}
}

func TestNullColumnSkipsValue(t *testing.T) {
	s := newTestStream(4, true)
	addDecodablePrefix(s)
	values := make([]byte, 4)
	binary.LittleEndian.PutUint32(values, 77)
	values = append(values, 1, 'x')
	addRows(s, 42, RowsWrite, RowsV2, 3, []byte{0x07}, nil,
		rowImage([]byte{0x02}, values))
	events, err := decodeStream(t, s.buf)
	if err != nil {
		t.Fatalf("decode: %v", err)
	}
	row := events[2].(*RowsEvent).Rows[0]
	if len(row.Columns) != 3 {
		t.Fatalf("columns = %d", len(row.Columns))
	}
	if !row.Columns[1].Null || row.Columns[1].Data != nil {
		t.Fatalf("middle column = %+v", row.Columns[1])
	}
	if row.Columns[2].String() != "x" {
		t.Fatalf("blob = %q", row.Columns[2].String())
	}
}

func TestJSONWithoutMetadata(t *testing.T) {
	s := newTestStream(4, true)
	addFormatDescription(s, 40)
	addTableMap(s, 6, []testColumn{{typ: MYSQL_TYPE_JSON}})
	addRows(s, 6, RowsWrite, RowsV2, 1, []byte{0x01}, nil,
		rowImage([]byte{0}, []byte{1, 0, 0, 0, 'j'}))
	events, err := decodeStream(t, s.buf)
	if err != nil {
		t.Fatalf("decode: %v", err)
	}
	row := events[2].(*RowsEvent).Rows[0]
	if len(row.Columns) != 1 || string(row.Columns[0].Data) != "j" {
		t.Fatalf("json column = %+v", row.Columns)
	}
}

func TestTableMapNullable(t *testing.T) {
	body := tableMapBody(7, "db", "t", orderColumns)
	body[len(body)-1] = 0x02
	s := newTestStream(4, true)
	addFormatDescription(s, 40)
	s.frame(TABLE_MAP_EVENT, body, nil)
	events, err := decodeStream(t, s.buf)
	if err != nil {
		t.Fatalf("decode: %v", err)
	}
	tm := events[1].(*TableMapEvent)
	if tm.Nullable(0) || !tm.Nullable(1) || tm.Nullable(2) {
		t.Fatalf("nullable = %v %v %v", tm.Nullable(0), tm.Nullable(1), tm.Nullable(2))
	}
}
