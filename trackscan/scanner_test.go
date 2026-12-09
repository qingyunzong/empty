package trackscan

import (
	"errors"
	"testing"
)

func TestValidStreamAndRunningStatus(t *testing.T) {
	payload := buildTrack(
		[]byte{0x90, 0x40, 0x7f}, // note on
		[]byte{0x41, 0x30},       // implicit running status
		[]byte{0x80, 0x40, 0x00}, // note off
		[]byte{0xF0, 0x02, 0xAA, 0xBB},
		[]byte{0xFF, 0x03, 0x04, 't', 'e', 's', 't'},
	)
	events, violations := ScanTrack(1, len(payload), payload)
	if len(violations) != 0 {
		t.Fatalf("unexpected violations: %+v", violations)
	}
	if len(events) != 6 {
		t.Fatalf("want 6 events (incl EOT), got %d", len(events))
	}
	if events[0].Status != 0x90 || events[1].Status != 0x90 || events[1].Offset == events[0].Offset {
		t.Fatalf("running status event wrong: %+v", events[:2])
	}
	if !events[4].IsMeta() || events[4].MetaType != 0x03 || string(events[4].Data) != "test" {
		t.Fatalf("meta event wrong: %+v", events[4])
	}
	if !events[5].IsEndOfTrack() {
		t.Fatalf("last event must be EOT: %+v", events[5])
	}
}

func TestImplicitStatusWithoutRunningState(t *testing.T) {
	// delta=0 then a data byte with no prior status, then a valid event.
	payload := append(encodeVLQ(nil, 0), 0x3C, 0x7F)
	payload = append(payload, buildTrack([]byte{0x90, 0x10, 0x20})...)
	events, violations := ScanTrack(3, len(payload), payload)
	var found bool
	for _, v := range violations {
		if v.Code == CodeImplicitStatus && v.TrackID == 3 && v.Offset == 1 && v.Byte == 0x3C {
			found = true
		}
	}
	if !found {
		t.Fatalf("missing precise implicit-status violation: %+v", violations)
	}
	if len(events) != 2 { // valid note + EOT after resync
		t.Fatalf("resync should recover valid event, got %+v", events)
	}
}

func TestVLQExceedsFourBytes(t *testing.T) {
	// Five continuation-style bytes; offset 1 (after delta position 0).
	payload := []byte{0x81, 0x80, 0x80, 0x80, 0x00}
	payload = append(payload, buildTrack([]byte{0x90, 0x10, 0x20})...)
	events, violations := ScanTrack(0, len(payload), payload)
	var found bool
	for _, v := range violations {
		if v.Code == CodeVLQTooLong && v.Offset == 4 && v.Declared == 5 {
			found = true
		}
	}
	if !found {
		t.Fatalf("missing VLQ over-length violation: %+v", violations)
	}
	if len(events) != 2 {
		t.Fatalf("parser should realign after bad VLQ, got %d events", len(events))
	}
}

func TestExtendedPayloadBeyondPhysicalEnd(t *testing.T) {
	// Guard says the track physically contains 8 bytes, but the sysex event
	// declares a 16-byte payload.
	physical := []byte{
		0x00,       // delta
		0xF0, 0x10, // sysex, declared length 16
		1, 2, 3, 4, 5, // only five payload bytes physically present
	}
	if len(physical) != 8 {
		t.Fatalf("test setup wrong: %d", len(physical))
	}
	events, violations := ScanTrack(9, len(physical), physical)
	var found bool
	for _, v := range violations {
		if v.Code == CodePayloadOverflow && v.TrackID == 9 && v.Declared == 16 &&
			v.Available == 5 && v.Offset == 1 && v.Byte == 0xF0 {
			found = true
		}
	}
	if !found {
		t.Fatalf("missing payload overflow with boundary details: %+v", violations)
	}
	if len(events) != 0 {
		t.Fatalf("overflow event must not be emitted, got %+v", events)
	}

	// Meta variant: declared length crosses the end.
	meta := []byte{0x00, 0xFF, 0x01, 0x0A, 'a', 'b'}
	_, violations = ScanTrack(0, len(meta), meta)
	var metaHit bool
	for _, v := range violations {
		if v.Code == CodePayloadOverflow && v.Declared == 10 && v.Available == 2 {
			metaHit = true
		}
	}
	if !metaHit {
		t.Fatalf("meta overflow details wrong: %+v", violations)
	}
}

func TestUnknownStatusAndResync(t *testing.T) {
	payload := append(encodeVLQ(nil, 0), 0xF1, 0x00)
	payload = append(payload, buildTrack([]byte{0x90, 0x10, 0x20})...)
	events, violations := ScanTrack(0, len(payload), payload)
	var found bool
	for _, v := range violations {
		if v.Code == CodeUnknownStatus && v.Byte == 0xF1 {
			found = true
		}
	}
	if !found {
		t.Fatalf("unknown status not reported: %+v", violations)
	}
	if len(events) != 2 {
		t.Fatalf("resync should recover, got %d events", len(events))
	}
}

func TestTruncatedInput(t *testing.T) {
	s := NewScanner(0, 0)
	if err := s.Feed([]byte{0x00, 0x90, 0x40}); err != nil {
		t.Fatalf("partial feed error: %v", err)
	}
	err := s.Feed(nil) // end of input flush
	if !errors.Is(err, ErrDone) {
		t.Fatalf("truncation should terminate scanner, got %v", err)
	}
	var found bool
	for _, v := range s.Violations() {
		if v.Code == CodeTruncatedInput {
			found = true
		}
	}
	if !found {
		t.Fatalf("truncation violation missing: %+v", s.Violations())
	}
	if err := s.Feed([]byte{0x00}); !errors.Is(err, ErrDone) {
		t.Fatalf("feeds after termination must return ErrDone, got %v", err)
	}
}

func TestTrailingDataAfterEndOfTrack(t *testing.T) {
	payload := buildTrack([]byte{0x90, 0x10, 0x20})
	payload = append(payload, 0xAA, 0xBB)
	events, violations := ScanTrack(0, len(payload), payload)
	var found bool
	for _, v := range violations {
		if v.Code == CodeTrailingData && v.Declared == 2 {
			found = true
		}
	}
	if !found {
		t.Fatalf("trailing data violation missing: %+v", violations)
	}
	if !events[len(events)-1].IsEndOfTrack() {
		t.Fatal("EOT must still be emitted")
	}
}

func TestFragmentationEquivalence(t *testing.T) {
	payload := buildTrack(
		[]byte{0x90, 0x40, 0x7f},
		[]byte{0x41, 0x30},
		[]byte{0xF0, 0x03, 1, 2, 3},
		[]byte{0xFF, 0x03, 0x02, 'o', 'k'},
	)
	wantEvents, wantViolations := ScanTrack(5, len(payload), payload)

	for _, chunk := range []int{1, 2, 3, 5, 7, 64} {
		s := NewScanner(5, len(payload))
		err := feedFragments(s, payload, chunk)
		if err != nil && !errors.Is(err, ErrDone) {
			t.Fatalf("chunk=%d unexpected err %v", chunk, err)
		}
		gotEvents := s.Events()
		gotViolations := s.Violations()
		if len(gotEvents) != len(wantEvents) || len(gotViolations) != len(wantViolations) {
			t.Fatalf("chunk=%d count mismatch events %d!=%d violations %d!=%d",
				chunk, len(gotEvents), len(wantEvents), len(gotViolations), len(wantViolations))
		}
		for i := range wantEvents {
			if !eventsEqual(gotEvents[i], wantEvents[i]) {
				t.Fatalf("chunk=%d event %d mismatch: %+v vs %+v", chunk, i, gotEvents[i], wantEvents[i])
			}
		}
	}
}

func TestMalformedFragmentationEquivalence(t *testing.T) {
	// Hostile stream mixing all three headline defects.
	payload := []byte{
		0x00, 0x12, 0x34, // implicit status without running state
		0x81, 0x80, 0x80, 0x80, 0x7F, // 5-byte VLQ
		0x90, 0x40, 0x7f, // valid event after resync
		0x00, 0xF0, 0x20, 1, 2, // sysex declaring 32 bytes, 2 present
		0x00, 0xFD, // unknown status
	}
	payload = append(payload, buildTrack()...)
	wantEvents, wantViolations := ScanTrack(2, len(payload), payload)

	for _, chunk := range []int{1, 2, 4, 9} {
		s := NewScanner(2, len(payload))
		_ = feedFragments(s, payload, chunk)
		if len(s.Events()) != len(wantEvents) || len(s.Violations()) != len(wantViolations) {
			t.Fatalf("chunk=%d mismatch: events %d!=%d violations %d!=%d",
				chunk, len(s.Events()), len(wantEvents), len(s.Violations()), len(wantViolations))
		}
		for i, v := range wantViolations {
			got := s.Violations()[i]
			if got.Code != v.Code || got.Offset != v.Offset || got.Declared != v.Declared ||
				got.Available != v.Available || got.Byte != v.Byte {
				t.Fatalf("chunk=%d violation %d mismatch: %+v vs %+v", chunk, i, got, v)
			}
		}
	}
}

func TestBufferLimit(t *testing.T) {
	s := NewScanner(0, 0, WithBufferLimit(16))
	err := s.Feed(make([]byte, 32))
	if err == nil {
		t.Fatal("buffer limit must produce an error")
	}
	var found bool
	for _, v := range s.Violations() {
		if v.Code == CodeBufferLimit && v.Available == 16 {
			found = true
		}
	}
	if !found {
		t.Fatalf("buffer limit violation missing: %+v", s.Violations())
	}
}

func TestExtremeLengthsDoNotAllocateOrPanic(t *testing.T) {
	// Sysex declaring 2^25-1 bytes with only two physically present: the
	// guard must reject it before any payload allocation.
	payload := []byte{0x00, 0xF0, 0x8F, 0xFF, 0xFF, 0x7F, 1, 2}
	events, violations := ScanTrack(1, len(payload), payload)
	if len(events) != 0 || len(violations) != 1 {
		t.Fatalf("huge sysex must yield one overflow violation, got %d/%d",
			len(events), len(violations))
	}
	v := violations[0]
	if v.Code != CodePayloadOverflow || v.Declared != 1<<25-1 || v.Available != 2 ||
		v.Offset != 1 || v.TrackID != 1 {
		t.Fatalf("overflow details wrong: %+v", v)
	}

	// Fragmented feeding must report the identical details.
	s := NewScanner(1, len(payload))
	_ = feedFragments(s, payload, 1)
	fv := s.Violations()
	if len(fv) != 1 || fv[0] != v {
		t.Fatalf("fragmented mismatch: %+v vs %+v", fv, v)
	}

	// Largest legal four-byte VLQ delta parses without overflow.
	maxDelta := []byte{0x8F, 0xFF, 0xFF, 0x7F, 0x90, 0x10, 0x20}
	maxDelta = append(maxDelta, buildTrack()...)
	ev, viol := ScanTrack(0, len(maxDelta), maxDelta)
	if len(viol) != 0 || ev[0].Delta != 1<<25-1 {
		t.Fatalf("max VLQ delta wrong: delta=%d violations=%+v", ev[0].Delta, viol)
	}
}

func TestInterceptorAndReset(t *testing.T) {
	rec := NewRecorder(false)
	s := NewScanner(0, 0, WithInterceptor(rec))
	payload := buildTrack([]byte{0x90, 0x10, 0x20})
	_ = feedFragments(s, payload, 3)
	if len(rec.Events()) != 2 || len(s.Events()) != 2 {
		t.Fatal("interceptor did not receive events")
	}
	s.Reset()
	if len(s.Events()) != 0 || len(s.Violations()) != 0 {
		t.Fatal("reset did not clear state")
	}
}

func TestScannerPool(t *testing.T) {
	pool := NewScannerPool(11, 0)
	s := pool.Get()
	_ = s.Feed(buildTrack())
	_ = s.Feed(nil)
	if len(s.Events()) == 0 {
		t.Fatal("pooled scanner did not parse")
	}
	pool.Put(s)
	s2 := pool.Get()
	if len(s2.Events()) != 0 {
		t.Fatal("pooled scanner was not reset on Get")
	}
}

func eventsEqual(a, b Event) bool {
	if a.TrackID != b.TrackID || a.Offset != b.Offset || a.Delta != b.Delta ||
		a.Status != b.Status || a.MetaType != b.MetaType || len(a.Data) != len(b.Data) {
		return false
	}
	for i := range a.Data {
		if a.Data[i] != b.Data[i] {
			return false
		}
	}
	return true
}
