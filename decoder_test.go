package binlog

import (
	"errors"
	"testing"
)

func TestStreamDecodeAllEventKinds(t *testing.T) {
	data := buildValidStream(t)
	events, err := decodeChunks(t, data, len(data))
	if err != nil {
		t.Fatalf("Feed: %v", err)
	}
	if got, want := len(events), 6; got != want {
		t.Fatalf("event count = %d, want %d", got, want)
	}
	fde, ok := events[0].(*FormatDescriptionEvent)
	if !ok {
		t.Fatalf("events[0] = %T, want *FormatDescriptionEvent", events[0])
	}
	if fde.BinlogVersion != 4 || !fde.ChecksumVerified || fde.ChecksumAlgorithm != 1 {
		t.Fatalf("unexpected FDE: %+v", fde)
	}
	tm, ok := events[1].(*TableMapEvent)
	if !ok {
		t.Fatalf("events[1] = %T, want *TableMapEvent", events[1])
	}
	if tm.TableID != 42 || tm.Database != "shop" || tm.Table != "orders" {
		t.Fatalf("unexpected table map: %+v", tm)
	}
	if tm.ColumnCount != 3 || len(tm.Columns) != 3 {
		t.Fatalf("unexpected columns: %+v", tm.Columns)
	}

	write, ok := events[2].(*RowsEvent)
	if !ok || write.Kind != RowsWrite || len(write.Rows) != 2 {
		t.Fatalf("unexpected write rows: %#v", events[2])
	}
	if write.Rows[0].Columns[1].String() != "alpha" {
		t.Fatalf("first name = %q", write.Rows[0].Columns[1].String())
	}
	if id, err := write.Rows[1].Columns[0].Uint64(); err != nil || id != 2 {
		t.Fatalf("second id = %d, %v", id, err)
	}
	if got := write.Rows[1].Columns[2].Data; string(got) != "bbb" {
		t.Fatalf("blob = %q", got)
	}
	if !write.ChecksumVerified {
		t.Fatal("rows event checksum was not recorded")
	}

	update, ok := events[3].(*RowsEvent)
	if !ok || update.Kind != RowsUpdate || len(update.Updates) != 1 {
		t.Fatalf("unexpected update rows: %#v", events[3])
	}
	if update.Updates[0].Before.Columns[1].String() != "gamma" ||
		update.Updates[0].After.Columns[1].String() != "delta" {
		t.Fatalf("unexpected update images: %+v", update.Updates[0])
	}

	del, ok := events[4].(*RowsEvent)
	if !ok || del.Kind != RowsDelete || len(del.Rows) != 1 {
		t.Fatalf("unexpected delete rows: %#v", events[4])
	}
	v1, ok := events[5].(*RowsEvent)
	if !ok || v1.Version != RowsV1 || len(v1.Rows) != 1 {
		t.Fatalf("unexpected v1 rows: %#v", events[5])
	}
}

func TestArbitraryChunkFeeding(t *testing.T) {
	data := buildValidStream(t)
	want, err := decodeChunks(t, data, len(data))
	if err != nil {
		t.Fatalf("whole: %v", err)
	}
	for _, chunk := range []int{1, 2, 3, 5, 7, 11, 17, 19, 23, 64} {
		chunk := chunk
		t.Run(string(rune('A'+chunk%26))+"-"+itoa(chunk), func(t *testing.T) {
			got, err := decodeChunks(t, data, chunk)
			if err != nil {
				t.Fatalf("chunk %d: %v", chunk, err)
			}
			if len(got) != len(want) {
				t.Fatalf("chunk %d: %d events, want %d", chunk, len(got), len(want))
			}
			for i := range want {
				if got[i].GetHeader().Type != want[i].GetHeader().Type {
					t.Fatalf("chunk %d event %d type %s, want %s",
						chunk, i, got[i].GetHeader().Type, want[i].GetHeader().Type)
				}
			}
			for _, ev := range got {
				if _, ok := ev.(*RowsEvent); ok {
					// Event bytes are owned; inspect after the decoder is
					// long gone and after many Feed calls.
					r := ev.(*RowsEvent)
					if len(r.Table.Database) == 0 {
						t.Fatal("table map bytes were invalidated")
					}
				}
			}
		})
	}
}

func TestFeedEachAndReset(t *testing.T) {
	data := buildValidStream(t)
	d := NewDecoder()
	count := 0
	for off := 0; off < len(data); off += 4 {
		end := off + 4
		if end > len(data) {
			end = len(data)
		}
		err := d.FeedEach(data[off:end], func(ev Event) error {
			count++
			if ev.GetHeader().Size != uint32(len(ev.RawBytes())) {
				t.Fatalf("header size %d, raw %d", ev.GetHeader().Size, len(ev.RawBytes()))
			}
			return nil
		})
		if err != nil {
			t.Fatalf("FeedEach: %v", err)
		}
	}
	if count != 6 {
		t.Fatalf("count = %d", count)
	}
	stats := d.Stats()
	if stats.Events != 6 || stats.Bytes != uint64(len(data)) {
		t.Fatalf("stats = %+v", stats)
	}
	d.Reset()
	if d.Stats() != (Stats{}) || d.Buffered() != 0 {
		t.Fatalf("reset left state: %+v buffered=%d", d.Stats(), d.Buffered())
	}
}

func TestQueryRotateAndXID(t *testing.T) {
	s := newTestStream(4, true)
	addFormatDescription(s, 40)
	addQuery(s)
	addXID(s, 0x1234)
	events, err := decodeChunks(t, s.buf, 3)
	if err != nil {
		t.Fatalf("decode: %v", err)
	}
	if len(events) != 3 {
		t.Fatalf("events = %d", len(events))
	}
	q, ok := events[1].(*QueryEvent)
	if !ok || q.Database != "shop" || q.Query != "INSERT INTO orders VALUES (1)" {
		t.Fatalf("query: %#v", events[1])
	}
	x, ok := events[2].(*XIDEvent)
	if !ok || x.XID != 0x1234 {
		t.Fatalf("xid: %#v", events[2])
	}
}

func TestChecksumDisabled(t *testing.T) {
	data := buildValidStream(t)
	d := NewDecoder(WithChecksumMode(ChecksumDisabled))
	events, err := d.Feed(data)
	if err != nil {
		t.Fatalf("disabled verification should still frame correctly: %v", err)
	}
	if len(events) != 6 {
		t.Fatalf("events = %d", len(events))
	}
	for _, ev := range events {
		if ev.GetHeader().Type == FORMAT_DESCRIPTION_EVENT {
			continue
		}
		rows, ok := ev.(*RowsEvent)
		if ok && rows.ChecksumVerified {
			t.Fatal("ChecksumDisabled must not mark a checksum verified")
		}
	}
}

func TestUnchecksummedStream(t *testing.T) {
	s := newTestStream(4, false)
	body := formatDescriptionBody(40)
	body = body[:len(body)-1] // no algorithm descriptor, no CRC
	s.frame(FORMAT_DESCRIPTION_EVENT, body, nil)
	addTableMap(s, 42, orderColumns)
	addRows(s, 42, RowsWrite, RowsV2, 3, []byte{0x07}, nil,
		rowImage([]byte{0}, orderValueBytes(9, "plain", []byte("z"))))

	events, err := decodeChunks(t, s.buf, 2)
	if err != nil {
		t.Fatalf("decode: %v", err)
	}
	if len(events) != 3 {
		t.Fatalf("events = %d", len(events))
	}
	fde := events[0].(*FormatDescriptionEvent)
	if fde.ChecksumEnabled || fde.ChecksumVerified {
		t.Fatalf("unexpected checksum state: %+v", fde)
	}
	rows := events[2].(*RowsEvent)
	if rows.Rows[0].Columns[1].String() != "plain" {
		t.Fatalf("row = %+v", rows.Rows[0])
	}
}

func TestRowsV2ExtraDataAndRotate(t *testing.T) {
	s := newTestStream(4, true)
	addFormatDescription(s, 40)
	addTableMap(s, 42, orderColumns)
	body := make([]byte, 0, 64)
	body = appendU48(body, 42)
	body = append(body, 1, 0)
	body = append(body, 3, 0, 'x', 'y', 'z')
	body = appendPacked(body, 3)
	body = append(body, 0x07)
	body = append(body, rowImage([]byte{0}, orderValueBytes(1, "a", []byte("b")))...)
	s.frame(WRITE_ROWS_EVENT_V2, body, nil)
	events, err := decodeChunks(t, s.buf, 5)
	if err != nil {
		t.Fatalf("decode: %v", err)
	}
	rows := events[2].(*RowsEvent)
	if string(rows.ExtraData) != "xyz" || len(rows.Rows) != 1 {
		t.Fatalf("rows = %+v", rows)
	}

	// A rotate clears table maps until the next table-map event.
	s = newTestStream(4, true)
	addFormatDescription(s, 40)
	addTableMap(s, 42, orderColumns)
	addRotate(s, 4, "mysql-bin.000002")
	addRows(s, 42, RowsWrite, RowsV2, 3, []byte{0x07}, nil,
		rowImage([]byte{0}, orderValueBytes(1, "a", []byte("b"))))
	_, err = Decode(s.buf)
	if !errors.Is(err, ErrMissingTableMap) {
		t.Fatalf("after rotate: %v, want ErrMissingTableMap", err)
	}
}

func TestDecodeConvenience(t *testing.T) {
	data := buildValidStream(t)
	events, err := Decode(data)
	if err != nil || len(events) != 6 {
		t.Fatalf("Decode: %d events, %v", len(events), err)
	}
	if _, err := Decode(data[:len(data)-1]); !errors.Is(err, ErrTruncated) {
		t.Fatalf("trailing err = %v, want ErrTruncated", err)
	}
	if _, err := NewDecoderWithOptions(Options{}).Feed(data[:0]); err != nil {
		t.Fatalf("options decoder: %v", err)
	}
}

func TestStrictPositions(t *testing.T) {
	data := buildValidStream(t)
	d := NewDecoder(WithStrictPositions(true), WithStartPosition(4))
	if _, err := d.Feed(data); err != nil {
		t.Fatalf("valid strict stream: %v", err)
	}

	s := newTestStream(4, true)
	addFormatDescription(s, 40)
	bad := uint32(44)
	s.frame(UNKNOWN_EVENT, nil, &bad)
	d = NewDecoder(WithStrictPositions(true), WithStartPosition(4))
	_, err := d.Feed(s.buf)
	if !errors.Is(err, ErrPositionGap) {
		t.Fatalf("err = %v, want ErrPositionGap", err)
	}
}

func itoa(n int) string {
	if n == 0 {
		return "0"
	}
	var b [20]byte
	i := len(b)
	for n > 0 {
		i--
		b[i] = byte('0' + n%10)
		n /= 10
	}
	return string(b[i:])
}
