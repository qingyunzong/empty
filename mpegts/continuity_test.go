package mpegts

import (
	"errors"
	"sync"
	"testing"
)

func continuityPacket(pid PID, cc byte, control AdaptationControl, discontinuity bool) *Packet {
	packet := &Packet{PID: pid, ContinuityCounter: cc, AdaptationControl: control}
	if control.HasAdaptation() {
		packet.Adaptation = &AdaptationField{DiscontinuityIndicator: discontinuity}
	}
	return packet
}

func TestContinuityTrackerNormalSequenceAndNonIncrementingAdaptation(t *testing.T) {
	tracker := NewContinuityTracker()
	pid := PID(0x0100)

	for _, cc := range []byte{0, 1, 2, 3} {
		events := tracker.Check(continuityPacket(pid, cc, AdaptationPayloadOnly, false), 0)
		if len(events) != 0 {
			t.Fatalf("CC %d produced events: %+v", cc, events)
		}
	}

	adaptOnly := continuityPacket(pid, 3, AdaptationFieldOnly, false)
	if events := tracker.Check(adaptOnly, 188); len(events) != 0 {
		t.Fatalf("adaptation-only repeated CC should be legal: %+v", events)
	}

	if events := tracker.Check(continuityPacket(pid, 4, AdaptationPayloadOnly, false), 376); len(events) != 0 {
		t.Fatalf("payload CC after adaptation-only should advance once: %+v", events)
	}
}

func TestContinuityTrackerDetectsGapDuplicateAndDiscontinuityFlag(t *testing.T) {
	tracker := NewContinuityTracker()
	pid := PID(0x0101)
	tracker.Check(continuityPacket(pid, 0, AdaptationPayloadOnly, false), 0)
	tracker.Check(continuityPacket(pid, 1, AdaptationPayloadOnly, false), 188)

	events := tracker.Check(continuityPacket(pid, 4, AdaptationPayloadOnly, false), 376)
	if len(events) != 1 || events[0].Kind != ContinuityGap || events[0].Missing != 2 {
		t.Fatalf("expected gap missing 2, got %+v", events)
	}

	events = tracker.Check(continuityPacket(pid, 4, AdaptationPayloadOnly, false), 564)
	if len(events) != 1 || events[0].Kind != ContinuityDuplicate || events[0].Repeat != 1 {
		t.Fatalf("expected duplicate, got %+v", events)
	}

	events = tracker.Check(continuityPacket(pid, 10, AdaptationFieldAndPayload, true), 752)
	if len(events) != 1 || events[0].Kind != ContinuityDiscontinuity {
		t.Fatalf("expected discontinuity reset, got %+v", events)
	}

	if events := tracker.Check(continuityPacket(pid, 11, AdaptationPayloadOnly, false), 940); len(events) != 0 {
		t.Fatalf("sequence after discontinuity should be valid: %+v", events)
	}
}

func TestContinuityTrackerConcurrentPIDs(t *testing.T) {
	tracker := NewContinuityTracker()
	var wg sync.WaitGroup
	for worker := 0; worker < 16; worker++ {
		wg.Add(1)
		go func(worker int) {
			defer wg.Done()
			pid := PID(0x0200 + worker)
			for cc := byte(0); cc < 64; cc++ {
				_ = tracker.Check(continuityPacket(pid, cc, AdaptationPayloadOnly, false), int64(cc*188))
			}
		}(worker)
	}
	wg.Wait()
}

func TestRejectionErrorsSupportIs(t *testing.T) {
	_, err := DecodePacket([]byte{0x47, 0, 0, 0})
	if !errors.Is(err, ErrTruncated) {
		t.Fatalf("expected ErrTruncated, got %v", err)
	}
}
