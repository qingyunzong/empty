package diskbuffer

import "testing"

func TestAckTrackerOutOfOrderWatermarkAndCompaction(t *testing.T) {
	tracker := newAckTracker(0, nil)

	tracker.ackIDs([]uint64{7, 8, 9})
	if tracker.watermark != 0 {
		t.Fatalf("watermark after high ack = %d, want 0", tracker.watermark)
	}
	if len(tracker.acked) != 1 || tracker.acked[0] != (IDRange{Start: 7, End: 9}) {
		t.Fatalf("acked ranges = %+v, want [7,9]", tracker.acked)
	}

	tracker.ackIDs([]uint64{1, 2, 3})
	if tracker.watermark != 3 {
		t.Fatalf("watermark after prefix ack = %d, want 3", tracker.watermark)
	}
	if got := tracker.ackedRanges(); len(got) != 1 {
		t.Fatalf("sparse ranges = %+v, want one [7,9] after compaction", got)
	} else if got[0] != (IDRange{Start: 7, End: 9}) {
		t.Fatalf("remaining sparse range = %+v, want [7,9]", got[0])
	}

	tracker.ackIDs([]uint64{10, 11, 12})
	if tracker.watermark != 3 {
		t.Fatalf("watermark after higher ack = %d, want 3", tracker.watermark)
	}
	if got := tracker.ackedRanges(); len(got) != 1 || got[0] != (IDRange{Start: 7, End: 12}) {
		t.Fatalf("sparse ranges = %+v, want merged [7,12]", got)
	}

	tracker.ackIDs([]uint64{4, 5, 6})
	if tracker.watermark != 12 {
		t.Fatalf("watermark after hole fill = %d, want 12", tracker.watermark)
	}
	if len(tracker.acked) != 0 {
		t.Fatalf("acked ranges after compaction = %+v, want empty", tracker.acked)
	}
}

func TestAckTrackerCoversSegmentRange(t *testing.T) {
	tracker := newAckTracker(10, []IDRange{{Start: 13, End: 14}, {Start: 20, End: 30}})
	if !tracker.coversRange(1, 10) {
		t.Fatal("range at watermark should be fully covered")
	}
	if tracker.coversRange(10, 12) {
		t.Fatal("range crossing an unacked boundary should not be covered")
	}
	if !tracker.coversRange(13, 14) {
		t.Fatal("discrete acked interval should cover its range")
	}
	if !tracker.coversRange(20, 30) {
		t.Fatal("discrete acked interval should cover its segment range")
	}
	if tracker.coversRange(19, 30) {
		t.Fatal("range with one unacked prefix should not be covered")
	}
}
