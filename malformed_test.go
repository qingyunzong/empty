package binlog

import (
	"encoding/binary"
	"errors"
	"hash/crc32"
	"testing"
)

func decodeStream(t *testing.T, data []byte) ([]Event, error) {
	t.Helper()
	defer func() {
		if r := recover(); r != nil {
			t.Fatalf("decoder panicked: %v", r)
		}
	}()
	return decodeChunks(t, data, 7)
}

func TestMalformedCommonHeader(t *testing.T) {
	makeHeader := func(size, next uint32) []byte {
		b := make([]byte, 19)
		b[4] = byte(HEARTBEAT_EVENT)
		binary.LittleEndian.PutUint32(b[9:13], size)
		binary.LittleEndian.PutUint32(b[13:17], next)
		return b
	}
	cases := []struct {
		name string
		data []byte
		want error
	}{
		{"size-below-header", makeHeader(18, 37), ErrEventSize},
		{"size-zero", makeHeader(0, 0), ErrEventSize},
		{"size-over-limit", makeHeader(DefaultMaxEventSize+1, 0), ErrEventSize},
		{"next-position-before-end", makeHeader(19, 5), ErrNextPosition},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			_, err := decodeStream(t, tc.data)
			if !errors.Is(err, tc.want) {
				t.Fatalf("err = %v, want %v", err, tc.want)
			}
		})
	}
}

func TestMalformedFormatDescription(t *testing.T) {
	t.Run("crc", func(t *testing.T) {
		s := newTestStream(4, true)
		addFormatDescription(s, 40)
		s.buf[len(s.buf)-1] ^= 0xff
		_, err := decodeStream(t, s.buf)
		if !errors.Is(err, ErrChecksum) {
			t.Fatalf("err = %v, want ErrChecksum", err)
		}
	})
	t.Run("binlog-version", func(t *testing.T) {
		body := formatDescriptionBody(40)
		body[0] = 3
		s := newTestStream(4, true)
		s.frame(FORMAT_DESCRIPTION_EVENT, body, nil)
		_, err := decodeStream(t, s.buf)
		if !errors.Is(err, ErrFormatDescription) {
			t.Fatalf("err = %v", err)
		}
	})
	t.Run("short-header-length", func(t *testing.T) {
		body := formatDescriptionBody(40)
		body[56] = 18
		s := newTestStream(4, true)
		s.frame(FORMAT_DESCRIPTION_EVENT, body, nil)
		_, err := decodeStream(t, s.buf)
		if !errors.Is(err, ErrFormatDescription) {
			t.Fatalf("err = %v", err)
		}
	})
	t.Run("empty-post-header-table", func(t *testing.T) {
		body := formatDescriptionBody(-1)
		body = append(body, 1)
		s := newTestStream(4, true)
		s.frame(FORMAT_DESCRIPTION_EVENT, body, nil)
		_, err := decodeStream(t, s.buf)
		if !errors.Is(err, ErrFormatDescription) {
			t.Fatalf("err = %v", err)
		}
	})
	t.Run("post-header-table-missing-type", func(t *testing.T) {
		s := newTestStream(4, true)
		addFormatDescription(s, 19)
		addTableMap(s, 42, orderColumns)
		addRows(s, 42, RowsWrite, RowsV2, 3, []byte{0x07}, nil,
			rowImage([]byte{0}, orderValueBytes(1, "a", []byte("b"))))
		_, err := decodeStream(t, s.buf)
		if !errors.Is(err, ErrPostHeaderTable) {
			t.Fatalf("err = %v, want ErrPostHeaderTable", err)
		}
	})
	t.Run("post-header-table-too-short", func(t *testing.T) {
		s := newTestStream(4, true)
		addFormatDescription(s, 8)
		_, err := decodeStream(t, s.buf)
		if !errors.Is(err, ErrFormatDescription) {
			t.Fatalf("err = %v, want ErrFormatDescription", err)
		}
	})
}

func TestMalformedTableMapMetadata(t *testing.T) {
	baseBody := func(typ byte, declared, actual int, trailing []byte) []byte {
		b := make([]byte, 0, 64)
		b = appendU48(b, 7)
		b = append(b, 1, 0)
		b = append(b, 2, 'd', 'b', 0, 1, 't', 0)
		b = appendPacked(b, 1)
		b = append(b, typ)
		b = appendPacked(b, uint64(declared))
		for i := 0; i < actual; i++ {
			b = append(b, 0)
		}
		b = append(b, trailing...)
		return b
	}
	cases := []struct {
		name string
		body []byte
		want error
	}{
		{"declared-past-body", baseBody(MYSQL_TYPE_VARCHAR, 5, 3, []byte{0}), ErrColumnMetadata},
		{"field-too-short", baseBody(MYSQL_TYPE_VARCHAR, 1, 1, []byte{0}), ErrColumnMetadata},
		{"trailing-metadata", baseBody(MYSQL_TYPE_LONG, 1, 1, []byte{0}), ErrColumnMetadata},
		{"unsupported-type", baseBody(243, 0, 0, []byte{0}), ErrUnsupportedType},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			s := newTestStream(4, true)
			addFormatDescription(s, 40)
			s.frame(TABLE_MAP_EVENT, tc.body, nil)
			_, err := decodeStream(t, s.buf)
			if !errors.Is(err, tc.want) {
				t.Fatalf("err = %v, want %v", err, tc.want)
			}
		})
	}
}

func TestMalformedTableMapNullBitmap(t *testing.T) {
	columns := make([]testColumn, 9)
	for i := range columns {
		columns[i].typ = MYSQL_TYPE_LONG
	}
	body := tableMapBody(9, "db", "t", columns)
	body = body[:len(body)-1] // declared bitmap needs 2 bytes, leave one
	s := newTestStream(4, true)
	addFormatDescription(s, 40)
	s.frame(TABLE_MAP_EVENT, body, nil)
	_, err := decodeStream(t, s.buf)
	if !errors.Is(err, ErrTableMap) {
		t.Fatalf("err = %v, want ErrTableMap", err)
	}
}

func addDecodablePrefix(s *testStream) {
	addFormatDescription(s, 40)
	addTableMap(s, 42, orderColumns)
}

func TestMalformedRows(t *testing.T) {
	present := []byte{0x07}
	cases := []struct {
		name string
		typ  EventType
		body []byte
		want error
	}{
		{
			name: "present-bitmap-tail-bits",
			typ:  WRITE_ROWS_EVENT_V2,
			body: rowsBody(42, RowsWrite, RowsV2, 3, []byte{0xff}, nil,
				rowImage([]byte{0}, orderValueBytes(1, "a", []byte("b")))),
			want: ErrRows,
		},
		{
			name: "null-bitmap-tail-bits",
			typ:  WRITE_ROWS_EVENT_V2,
			body: rowsBody(42, RowsWrite, RowsV2, 3, present, nil,
				[]byte{0xff}),
			want: ErrNullBitmap,
		},
		{
			name: "truncated-values",
			typ:  WRITE_ROWS_EVENT_V2,
			body: rowsBody(42, RowsWrite, RowsV2, 3, present, nil,
				[]byte{0}),
			want: ErrRows,
		},
		{
			name: "update-missing-after-image",
			typ:  UPDATE_ROWS_EVENT_V2,
			body: rowsBody(42, RowsUpdate, RowsV2, 3, present, present,
				rowImage([]byte{0}, orderValueBytes(1, "a", []byte("b")))),
			want: ErrNullBitmap,
		},
		{
			name: "column-count-mismatch",
			typ:  WRITE_ROWS_EVENT_V2,
			body: rowsBody(42, RowsWrite, RowsV2, 4, []byte{0x0f}, nil,
				[]byte{0}),
			want: ErrRows,
		},
		{
			name: "unknown-table",
			typ:  WRITE_ROWS_EVENT_V2,
			body: rowsBody(99, RowsWrite, RowsV2, 3, present, nil,
				rowImage([]byte{0}, orderValueBytes(1, "a", []byte("b")))),
			want: ErrMissingTableMap,
		},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			s := newTestStream(4, true)
			addDecodablePrefix(s)
			s.frame(tc.typ, tc.body, nil)
			_, err := decodeStream(t, s.buf)
			if !errors.Is(err, tc.want) {
				t.Fatalf("err = %v, want %v", err, tc.want)
			}
		})
	}
}

func TestRowsCRC(t *testing.T) {
	s := newTestStream(4, true)
	addDecodablePrefix(s)
	addRows(s, 42, RowsWrite, RowsV2, 3, []byte{0x07}, nil,
		rowImage([]byte{0}, orderValueBytes(1, "a", []byte("b"))))
	s.buf[len(s.buf)-1] ^= 0x40
	_, err := decodeStream(t, s.buf)
	if !errors.Is(err, ErrChecksum) {
		t.Fatalf("err = %v, want ErrChecksum", err)
	}
}

func TestChecksumRequiredWithoutTrailer(t *testing.T) {
	s := newTestStream(4, false)
	addFormatDescription(s, 40)
	d := NewDecoder(WithChecksumMode(ChecksumRequired))
	_, err := d.Feed(s.buf)
	if !errors.Is(err, ErrChecksumMissing) && !errors.Is(err, ErrChecksum) {
		t.Fatalf("err = %v", err)
	}
}

func TestFatalFrameStaysFatalUntilReset(t *testing.T) {
	bad := make([]byte, 19)
	bad[4] = byte(HEARTBEAT_EVENT)
	binary.LittleEndian.PutUint32(bad[9:13], 10)
	d := NewDecoder()
	if _, err := d.Feed(bad); !errors.Is(err, ErrEventSize) {
		t.Fatalf("err = %v", err)
	}
	good := make([]byte, 19)
	good[4] = byte(HEARTBEAT_EVENT)
	binary.LittleEndian.PutUint32(good[9:13], 19)
	if _, err := d.Feed(good); !errors.Is(err, ErrEventSize) {
		t.Fatalf("sticky err = %v", err)
	}
	d.Reset()
	if _, err := d.Feed(good); err != nil {
		t.Fatalf("after reset: %v", err)
	}
}

func TestChecksumAndPositionUseCRC(t *testing.T) {
	// Guard against a fixture that silently stopped producing valid CRCs.
	s := newTestStream(4, true)
	frame := s.frame(UNKNOWN_EVENT, []byte{1, 2, 3}, nil)
	want := binary.LittleEndian.Uint32(frame[len(frame)-4:])
	got := crc32.ChecksumIEEE(frame[:len(frame)-4])
	if want != got {
		t.Fatalf("fixture CRC = %08x, want %08x", want, got)
	}
}
