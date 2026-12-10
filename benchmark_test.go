package binlog

import (
	"fmt"
	"runtime"
	"testing"
	"time"
)

func buildBenchStream(t testing.TB, rowEvents int) []byte {
	t.Helper()
	s := newTestStream(4, true)
	addFormatDescription(s, 40)
	addTableMap(s, 42, orderColumns)
	present := []byte{0x07}
	for i := 0; i < rowEvents; i++ {
		id := uint32(i + 1)
		addRows(s, 42, RowsWrite, RowsV2, 3, present, nil,
			rowImage([]byte{0}, orderValueBytes(id, "benchmark", []byte("payload"))),
			rowImage([]byte{0}, orderValueBytes(id+1, "row", []byte("blob"))))
	}
	return s.buf
}

func BenchmarkDecodeRows(b *testing.B) {
	const rowEvents = 1000
	stream := buildBenchStream(b, rowEvents)
	want := rowEvents + 2
	b.ReportAllocs()
	b.SetBytes(int64(len(stream)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		d := NewDecoder()
		events, err := d.Feed(stream)
		if err != nil {
			b.Fatal(err)
		}
		if len(events) != want {
			b.Fatalf("events = %d, want %d", len(events), want)
		}
	}
	b.StopTimer()
	seconds := b.Elapsed().Seconds()
	if seconds > 0 {
		b.ReportMetric(float64(want*b.N)/seconds, "events/s")
	}
}

func TestThroughputFloor(t *testing.T) {
	if testing.Short() {
		t.Skip("throughput test skipped in -short mode")
	}
	if raceDetectorEnabled {
		t.Skip("throughput floor is measured without the race detector")
	}
	const rowEvents = 50_000
	stream := buildBenchStream(t, rowEvents)
	want := rowEvents + 2

	old := runtime.GOMAXPROCS(1)
	defer runtime.GOMAXPROCS(old)

	// Warm up the decoder and allocator before measuring.
	d := NewDecoder()
	if _, err := d.Feed(stream); err != nil {
		t.Fatal(err)
	}
	runtime.GC()

	start := time.Now()
	d = NewDecoder()
	events, err := d.Feed(stream)
	elapsed := time.Since(start)
	if err != nil {
		t.Fatal(err)
	}
	if len(events) != want {
		t.Fatalf("events = %d, want %d", len(events), want)
	}
	rate := float64(want) / elapsed.Seconds()
	t.Logf("decoded %d events in %v (%.0f events/s, single core)", want, elapsed, rate)
	if rate < 450_000 {
		t.Fatalf("throughput %.0f events/s is below 450000 events/s", rate)
	}
}

func ExampleDecoder() {
	stream := buildValidStream(nil)
	d := NewDecoder()
	events, err := d.Feed(stream)
	if err != nil {
		panic(err)
	}
	for _, ev := range events {
		switch e := ev.(type) {
		case *FormatDescriptionEvent:
			fmt.Println("format", e.BinlogVersion, "checksum", e.ChecksumEnabled)
		case *RowsEvent:
			fmt.Println("rows", e.Kind, len(e.Rows)+len(e.Updates))
		}
	}
	// Output:
	// format 4 checksum true
	// rows WRITE 2
	// rows UPDATE 1
	// rows DELETE 1
	// rows WRITE 1
}
