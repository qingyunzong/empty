package binlog_test

import (
	"encoding/binary"
	"testing"

	binlog "prescreen.local/ps-4d3ab0856c"
)

func TestExportedAPI(t *testing.T) {
	frame := make([]byte, 19)
	binary.LittleEndian.PutUint32(frame[0:4], 123)
	frame[4] = byte(binlog.HEARTBEAT_EVENT)
	binary.LittleEndian.PutUint32(frame[9:13], 19)
	binary.LittleEndian.PutUint32(frame[13:17], 19)

	events, err := binlog.Decode(frame,
		binlog.WithChecksumMode(binlog.ChecksumAuto),
		binlog.WithMaxEventSize(1<<20),
	)
	if err != nil {
		t.Fatal(err)
	}
	if len(events) != 1 {
		t.Fatalf("events = %d", len(events))
	}
	ev := events[0]
	if ev.GetHeader().Type != binlog.HEARTBEAT_EVENT || ev.GetHeader().Timestamp != 123 {
		t.Fatalf("header = %+v", ev.GetHeader())
	}
	if len(ev.RawBytes()) != 19 {
		t.Fatalf("raw = %d", len(ev.RawBytes()))
	}
	generic, ok := ev.(*binlog.GenericEvent)
	if !ok || generic.Body == nil {
		t.Fatalf("event = %T", ev)
	}

	d := binlog.NewDecoderWithOptions(binlog.Options{
		MaxEventSize: 1 << 20,
		MaxColumns:   8,
	})
	if _, err := d.Feed(frame); err != nil {
		t.Fatal(err)
	}
	if d.Buffered() != 0 || d.Options().MaxColumns != 8 {
		t.Fatalf("decoder state: buffered=%d options=%+v", d.Buffered(), d.Options())
	}
}
