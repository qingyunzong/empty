package openvpn

import (
	"errors"
	"sync"
	"sync/atomic"
	"testing"
)

func testSessionKey(connectionID string, sessionByte byte) SessionKey {
	return SessionKey{
		ConnectionID: connectionID,
		SessionID:    testSessionID(sessionByte),
	}
}

func TestWindow64BitSliding(t *testing.T) {
	window := NewWindow()
	for sequence := uint64(1); sequence <= 64; sequence++ {
		if err := window.Check(sequence); err != nil {
			t.Fatalf("Check(%d): %v", sequence, err)
		}
	}

	if err := window.Check(1); !errors.Is(err, ErrReplay) {
		t.Fatalf("seq 1 duplicate error = %v, want ErrReplay", err)
	}
	if err := window.Check(64); !errors.Is(err, ErrReplay) {
		t.Fatalf("seq 64 duplicate error = %v, want ErrReplay", err)
	}

	if err := window.Check(65); err != nil {
		t.Fatalf("Check(65): %v", err)
	}
	if err := window.Check(1); !errors.Is(err, ErrSequenceTooOld) {
		t.Fatalf("seq 1 after window advance error = %v, want ErrSequenceTooOld", err)
	}
	if err := window.Check(2); !errors.Is(err, ErrReplay) {
		t.Fatalf("seq 2 still inside window error = %v, want ErrReplay", err)
	}
	if err := window.Check(66); err != nil {
		t.Fatalf("Check(66): %v", err)
	}

	outOfOrder := NewWindow()
	for _, sequence := range []uint64{10, 5, 1} {
		if err := outOfOrder.Check(sequence); err != nil {
			t.Fatalf("out-of-order Check(%d): %v", sequence, err)
		}
	}
	for _, sequence := range []uint64{5, 1, 10} {
		if err := outOfOrder.Check(sequence); !errors.Is(err, ErrReplay) {
			t.Fatalf("repeat Check(%d) = %v, want ErrReplay", sequence, err)
		}
	}

	outOfOrder.Reset()
	if err := outOfOrder.Check(1); err != nil {
		t.Fatalf("Reset then Check(1): %v", err)
	}
}

func TestReplayCheckerBoundedSessions(t *testing.T) {
	checker := NewReplayChecker(WithMaxSessions(4))
	for index := byte(0); index < 10; index++ {
		key := testSessionKey("connection", index)
		if err := checker.Check(key, 1); err != nil {
			t.Fatalf("insert session %d: %v", index, err)
		}
	}

	if count := checker.SessionCount(); count != 4 {
		t.Fatalf("SessionCount = %d, want 4", count)
	}

	oldestSurviving := testSessionKey("connection", 6)
	if err := checker.Check(oldestSurviving, 2); err != nil {
		t.Fatalf("LRU survivor check: %v", err)
	}

	if removed := checker.ResetConnection("connection"); removed != 4 {
		t.Fatalf("ResetConnection removed %d, want 4", removed)
	}
	if count := checker.SessionCount(); count != 0 {
		t.Fatalf("after reset SessionCount = %d, want 0", count)
	}

	other := testSessionKey("other-connection", 1)
	if err := checker.Check(other, 1); err != nil {
		t.Fatal(err)
	}
	if removed := checker.ResetConnection("connection"); removed != 0 {
		t.Fatalf("reset missing connection removed %d", removed)
	}
	if count := checker.SessionCount(); count != 1 {
		t.Fatalf("other connection session count = %d, want 1", count)
	}
}

func TestReplayCheckerConcurrentUniqueSessions(t *testing.T) {
	checker := NewReplayChecker()
	const goroutines = 16
	const sequencesPerGoroutine = 2000

	var waitGroup sync.WaitGroup
	for goroutine := 0; goroutine < goroutines; goroutine++ {
		waitGroup.Add(1)
		go func(goroutine int) {
			defer waitGroup.Done()
			key := testSessionKey("concurrent", byte(goroutine))
			for sequence := uint64(1); sequence <= sequencesPerGoroutine; sequence++ {
				if err := checker.Check(key, sequence); err != nil {
					t.Errorf("unique session %d sequence %d: %v", goroutine, sequence, err)
					return
				}
				if err := checker.Check(key, sequence); !errors.Is(err, ErrReplay) {
					t.Errorf("duplicate session %d sequence %d: %v", goroutine, sequence, err)
					return
				}
			}
		}(goroutine)
	}
	waitGroup.Wait()

	if count := checker.SessionCount(); count != goroutines {
		t.Fatalf("SessionCount = %d, want %d", count, goroutines)
	}
}

func TestReplayCheckerConcurrentSameSequence(t *testing.T) {
	checker := NewReplayChecker()
	key := testSessionKey("shared", 9)
	var accepted atomic.Int64
	var waitGroup sync.WaitGroup

	for goroutine := 0; goroutine < 32; goroutine++ {
		waitGroup.Add(1)
		go func() {
			defer waitGroup.Done()
			err := checker.Check(key, 42)
			if err == nil {
				accepted.Add(1)
			} else if !errors.Is(err, ErrReplay) {
				t.Errorf("concurrent Check: %v", err)
			}
		}()
	}
	waitGroup.Wait()

	if accepted.Load() != 1 {
		t.Fatalf("accepted concurrent same sequence %d times, want exactly 1", accepted.Load())
	}
}

func TestAuditorHardResetClearsConnection(t *testing.T) {
	checker := NewReplayChecker()
	auditor := NewAuditor("tcp-connection-1", checker)
	oldSession := testSessionID(0x77)
	newSession := testSessionID(0x99)

	control := &Frame{
		Opcode:          OpPControlV1,
		KeyID:           0,
		SessionID:       oldSession,
		ControlPacketID: 1,
		Payload:         []byte("old"),
	}
	if verdict, err := auditor.Observe(control); err != nil || verdict != VerdictAccepted {
		t.Fatalf("first control verdict=%d err=%v", verdict, err)
	}
	if verdict, err := auditor.Observe(control); !errors.Is(err, ErrReplay) || verdict != VerdictDuplicate {
		t.Fatalf("duplicate control verdict=%d err=%v", verdict, err)
	}

	reset := &Frame{
		Opcode:          OpPControlHardResetClientV2,
		SessionID:       newSession,
		ControlPacketID: 1,
	}
	if verdict, err := auditor.Observe(reset); err != nil || verdict != VerdictAccepted {
		t.Fatalf("hard reset verdict=%d err=%v", verdict, err)
	}

	if verdict, err := auditor.Observe(control); err != nil || verdict != VerdictAccepted {
		t.Fatalf("old session after reset verdict=%d err=%v", verdict, err)
	}

	otherAuditor := NewAuditor("tcp-connection-2", checker)
	otherControl := &Frame{
		Opcode:          OpPControlV1,
		SessionID:       oldSession,
		ControlPacketID: 1,
	}
	if verdict, err := otherAuditor.Observe(otherControl); err != nil || verdict != VerdictAccepted {
		t.Fatalf("other connection should have independent window: verdict=%d err=%v", verdict, err)
	}

	ack := &Frame{Opcode: OpPAckV1, SessionID: oldSession, AckIDs: []uint32{1}}
	if verdict, err := auditor.Observe(ack); err != nil || verdict != VerdictIgnored {
		t.Fatalf("ACK verdict=%d err=%v, want ignored", verdict, err)
	}
	data := &Frame{Opcode: OpPDataV2, PeerID: 1, Payload: []byte("cipher")}
	if verdict, err := auditor.Observe(data); err != nil || verdict != VerdictIgnored {
		t.Fatalf("data verdict=%d err=%v, want ignored", verdict, err)
	}
}
