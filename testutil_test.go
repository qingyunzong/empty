package binlog

import (
	"encoding/binary"
	"hash/crc32"
	"testing"
)

type testStream struct {
	buf       []byte
	pos       uint32
	timestamp uint32
	checksum  bool
}

func newTestStream(start uint32, checksum bool) *testStream {
	return &testStream{
		pos:       start,
		timestamp: 1_700_000_000,
		checksum:  checksum,
	}
}

func (s *testStream) frame(t EventType, body []byte, nextOverride *uint32) []byte {
	size := commonHeaderSize + len(body)
	if s.checksum {
		size += 4
	}
	frame := make([]byte, size)
	binary.LittleEndian.PutUint32(frame[0:4], s.timestamp)
	frame[4] = byte(t)
	binary.LittleEndian.PutUint32(frame[5:9], 17)
	binary.LittleEndian.PutUint32(frame[9:13], uint32(size))
	next := s.pos + uint32(size)
	if nextOverride != nil {
		next = *nextOverride
	}
	binary.LittleEndian.PutUint32(frame[13:17], next)
	binary.LittleEndian.PutUint16(frame[17:19], 0)
	copy(frame[19:], body)
	if s.checksum {
		sum := crc32.ChecksumIEEE(frame[:size-4])
		binary.LittleEndian.PutUint32(frame[size-4:], sum)
	}
	s.buf = append(s.buf, frame...)
	s.pos += uint32(size)
	s.timestamp++
	return frame
}

func appendPacked(dst []byte, v uint64) []byte {
	switch {
	case v < 0xfb:
		return append(dst, byte(v))
	case v <= 0xffff:
		return append(dst, 0xfc, byte(v), byte(v>>8))
	case v <= 0xffffff:
		return append(dst, 0xfd, byte(v), byte(v>>8), byte(v>>16))
	default:
		var b [9]byte
		b[0] = 0xfe
		binary.LittleEndian.PutUint64(b[1:], v)
		return append(dst, b[:]...)
	}
}

func appendU48(dst []byte, v uint64) []byte {
	return append(dst,
		byte(v), byte(v>>8), byte(v>>16), byte(v>>24), byte(v>>32), byte(v>>40))
}

func formatDescriptionBody(postHeaderEntries int) []byte {
	body := make([]byte, 57)
	binary.LittleEndian.PutUint16(body[0:2], 4)
	copy(body[2:52], []byte("8.0.36-test-version"))
	binary.LittleEndian.PutUint32(body[52:56], 1_700_000_000)
	body[56] = 19
	if postHeaderEntries < 0 {
		return body
	}
	table := make([]byte, postHeaderEntries)
	set := func(t EventType, n byte) {
		if int(t)-1 >= 0 && int(t)-1 < len(table) {
			table[int(t)-1] = n
		}
	}
	set(START_EVENT_V3, 56)
	set(QUERY_EVENT, 13)
	set(ROTATE_EVENT, 8)
	set(FORMAT_DESCRIPTION_EVENT, 84)
	set(TABLE_MAP_EVENT, 8)
	set(WRITE_ROWS_EVENT_V1, 8)
	set(UPDATE_ROWS_EVENT_V1, 8)
	set(DELETE_ROWS_EVENT_V1, 8)
	set(WRITE_ROWS_EVENT_V2, 10)
	set(UPDATE_ROWS_EVENT_V2, 10)
	set(DELETE_ROWS_EVENT_V2, 10)
	body = append(body, table...)
	// Checksum algorithm descriptor for CRC-32.
	body = append(body, 1)
	return body
}

func addFormatDescription(s *testStream, entries int) []byte {
	return s.frame(FORMAT_DESCRIPTION_EVENT, formatDescriptionBody(entries), nil)
}

type testColumn struct {
	typ  byte
	meta []byte
}

func tableMapBody(tableID uint64, database, table string, columns []testColumn) []byte {
	body := make([]byte, 0, 64)
	body = appendU48(body, tableID)
	body = append(body, 1, 0) // flags
	body = append(body, byte(len(database)))
	body = append(body, database...)
	body = append(body, 0)
	body = append(body, byte(len(table)))
	body = append(body, table...)
	body = append(body, 0)
	body = appendPacked(body, uint64(len(columns)))
	for _, col := range columns {
		body = append(body, col.typ)
	}
	var metadata []byte
	for _, col := range columns {
		metadata = append(metadata, col.meta...)
	}
	body = appendPacked(body, uint64(len(metadata)))
	body = append(body, metadata...)
	bitmap := make([]byte, (len(columns)+7)/8)
	body = append(body, bitmap...)
	return body
}

func addTableMap(s *testStream, tableID uint64, columns []testColumn) []byte {
	return s.frame(TABLE_MAP_EVENT,
		tableMapBody(tableID, "shop", "orders", columns), nil)
}

func rowsBody(tableID uint64, kind RowsKind, version RowsVersion,
	columnCount int, present, update []byte, images ...[]byte,
) []byte {
	body := make([]byte, 0, 64)
	body = appendU48(body, tableID)
	body = append(body, 1, 0) // flags
	if version == RowsV2 {
		body = append(body, 0, 0) // extra data length
	}
	body = appendPacked(body, uint64(columnCount))
	body = append(body, present...)
	if kind == RowsUpdate {
		body = append(body, update...)
	}
	for _, image := range images {
		body = append(body, image...)
	}
	return body
}

func rowImage(nulls, values []byte) []byte {
	image := make([]byte, 0, len(nulls)+len(values))
	image = append(image, nulls...)
	image = append(image, values...)
	return image
}

func addRows(s *testStream, tableID uint64, kind RowsKind, version RowsVersion,
	columnCount int, present, update []byte, images ...[]byte,
) []byte {
	t := WRITE_ROWS_EVENT_V2
	switch {
	case kind == RowsUpdate && version == RowsV2:
		t = UPDATE_ROWS_EVENT_V2
	case kind == RowsDelete && version == RowsV2:
		t = DELETE_ROWS_EVENT_V2
	case kind == RowsUpdate:
		t = UPDATE_ROWS_EVENT_V1
	case kind == RowsDelete:
		t = DELETE_ROWS_EVENT_V1
	case version == RowsV1:
		t = WRITE_ROWS_EVENT_V1
	}
	return s.frame(t, rowsBody(tableID, kind, version, columnCount, present, update, images...), nil)
}

func queryBody(database, query string) []byte {
	body := make([]byte, 13, 13+len(database)+1+len(query))
	binary.LittleEndian.PutUint32(body[0:4], 99)
	binary.LittleEndian.PutUint32(body[4:8], 7)
	body[8] = byte(len(database))
	binary.LittleEndian.PutUint16(body[9:11], 0)
	binary.LittleEndian.PutUint16(body[11:13], 0)
	body = append(body, database...)
	body = append(body, 0)
	body = append(body, query...)
	return body
}

var (
	orderColumns = []testColumn{
		{typ: MYSQL_TYPE_LONG},
		{typ: MYSQL_TYPE_VARCHAR, meta: []byte{20, 0}},
		{typ: MYSQL_TYPE_BLOB, meta: []byte{1}},
	}
)

func orderValueBytes(id uint32, name string, blob []byte) []byte {
	v := make([]byte, 0, 4+1+len(name)+1+len(blob))
	var b [4]byte
	binary.LittleEndian.PutUint32(b[:], id)
	v = append(v, b[:]...)
	v = append(v, byte(len(name)))
	v = append(v, name...)
	v = append(v, byte(len(blob)))
	v = append(v, blob...)
	return v
}

func buildValidStream(t testing.TB) []byte {
	s := newTestStream(4, true)
	addFormatDescription(s, 40)
	addTableMap(s, 42, orderColumns)
	present := []byte{0x07}
	addRows(s, 42, RowsWrite, RowsV2, 3, present, nil,
		rowImage([]byte{0}, orderValueBytes(1, "alpha", []byte("aa"))),
		rowImage([]byte{0}, orderValueBytes(2, "beta", []byte("bbb"))))
	addRows(s, 42, RowsUpdate, RowsV2, 3, present, present,
		rowImage([]byte{0}, orderValueBytes(3, "gamma", []byte("cccc"))),
		rowImage([]byte{0}, orderValueBytes(3, "delta", []byte("ddddd"))))
	addRows(s, 42, RowsDelete, RowsV2, 3, present, nil,
		rowImage([]byte{0}, orderValueBytes(4, "gone", []byte("x"))))
	addRows(s, 42, RowsWrite, RowsV1, 3, present, nil,
		rowImage([]byte{0}, orderValueBytes(5, "v1", []byte("y"))))
	return s.buf
}

func addQuery(s *testStream) []byte {
	return s.frame(QUERY_EVENT, queryBody("shop", "INSERT INTO orders VALUES (1)"), nil)
}

func addXID(s *testStream, xid uint64) []byte {
	body := make([]byte, 8)
	binary.LittleEndian.PutUint64(body, xid)
	return s.frame(XID_EVENT, body, nil)
}

func addRotate(s *testStream, position uint64, nextLog string) []byte {
	body := make([]byte, 8, 8+len(nextLog))
	binary.LittleEndian.PutUint64(body, position)
	body = append(body, nextLog...)
	return s.frame(ROTATE_EVENT, body, nil)
}

func decodeChunks(t testing.TB, data []byte, chunkSize int) ([]Event, error) {
	t.Helper()
	d := NewDecoder()
	var events []Event
	for off := 0; off < len(data); {
		end := off + chunkSize
		if end > len(data) {
			end = len(data)
		}
		got, err := d.Feed(data[off:end])
		events = append(events, got...)
		if err != nil {
			return events, err
		}
		off = end
	}
	return events, nil
}
