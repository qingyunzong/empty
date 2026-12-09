package openvpnframe_test

import (
	"errors"
	"sync"
	"testing"

	ovf "prescreen.local/ps-2bdb1f7495"
)

func TestReplayWindowBasics(t *testing.T) {
	w := ovf.NewReplayWindow(8)
	if !w.Accept(1) {
		t.Fatal("first packet must be accepted")
	}
	if w.Max() != 1 {
		t.Errorf("Max = %d want 1", w.Max())
	}
	if w.Accept(1) {
		t.Fatal("exact replay must be rejected")
	}
	if !w.Accept(2) {
		t.Fatal("sequence 2 must be accepted")
	}
	if w.Accept(1) {
		t.Fatal("old in-window duplicate must be rejected")
	}
	if !w.Accept(5) {
		t.Fatal("sequence 5 (advance) must be accepted")
	}
	// Window size 8: ids below 5-8 are stale. id 1 is now distance 4,
	// still inside; id 0 would be distance 5 inside too. Advance to 20
	// pushes every tracked id out.
	if !w.Accept(20) {
		t.Fatal("sequence 20 must be accepted")
	}
	if w.Accept(5) {
		t.Fatal("id 5 is outside the window after advance to 20")
	}
	if w.Accept(20) {
		t.Fatal("id 20 replay must be rejected")
	}

	w.Reset()
	if !w.Accept(1) {
		t.Fatal("after Reset the window must accept id 1 again")
	}
}

func TestReplayWindowWrapAround(t *testing.T) {
	w := ovf.NewReplayWindow(16)
	if !w.Accept(0xfffffffe) {
		t.Fatal("wrap baseline rejected")
	}
	if !w.Accept(0xffffffff) {
		t.Fatal("id 0xffffffff (one ahead) rejected")
	}
	if !w.Accept(0) {
		t.Fatal("id 0 after uint32 rollover rejected")
	}
	if w.Accept(0xffffffff) {
		t.Fatal("replay of 0xffffffff after wrap must be rejected")
	}
}

func TestReplayWindowDefaultSizeClamp(t *testing.T) {
	if w := ovf.NewReplayWindow(0); w.Size() != ovf.DefaultReplayWindowSize {
		t.Errorf("zero size => %d want %d", w.Size(), ovf.DefaultReplayWindowSize)
	}
	if w := ovf.NewReplayWindow(1000); w.Size() != ovf.DefaultReplayWindowSize {
		t.Errorf("oversized window => %d want %d", w.Size(), ovf.DefaultReplayWindowSize)
	}
	if w := ovf.NewReplayWindow(1); w.Size() != 1 {
		t.Errorf("size 1 not preserved: %d", w.Size())
	}
}

func TestReplayRegistrySessions(t *testing.T) {
	r := ovf.NewReplayRegistry(8)
	localA := testSID(0x11)
	remoteA := testSID(0x22)
	localB := testSID(0x33)
	remoteB := testSID(0x44)
	keyA := ovf.SessionKey(localA, remoteA)
	keyB := ovf.SessionKey(localB, remoteB)

	if !r.Accept(keyA, 1) || r.Accept(keyA, 1) {
		t.Fatal("session A first/replay behavior wrong")
	}
	// Same sequence number in an independent session must be accepted.
	if !r.Accept(keyB, 1) {
		t.Fatal("session B must have an independent window")
	}
	if r.Len() != 2 {
		t.Errorf("Len = %d want 2", r.Len())
	}
	r.Reset(keyA)
	if r.Len() != 1 {
		t.Errorf("after Reset Len = %d want 1", r.Len())
	}
	if !r.Accept(keyA, 1) {
		t.Fatal("reset session A must accept seq 1 again")
	}
}

// TestValidatorTruncatedAuthDoesNotAdvanceReplay is the regression for the
// stated bypass: a frame with a truncated HMAC tail must be rejected before
// the replay window records its sequence, so a later complete frame carrying
// the same sequence is still accepted.
func TestValidatorTruncatedAuthDoesNotAdvanceReplay(t *testing.T) {
	rw := ovf.NewReplayWindow(8)
	v := &ovf.Validator{AuthTailLength: ovf.AuthLenSHA1, Replay: rw}

	makeACKFrame := func(seq uint32, truncateTail int) []byte {
		frame := mustEncode(t, ovf.ControlSpec{
			Opcode: ovf.OpcodeAckV1, KeyID: 0,
			LocalSession:  testSID(0x01),
			RemoteSession: testSID(0x02),
			Sequence:      seq,
			ACKs:          []uint32{seq - 1, seq - 2},
		})
		framed := append(append([]byte{}, frame...), make([]byte, ovf.AuthLenSHA1)...)
		if truncateTail > 0 {
			framed = framed[:len(framed)-truncateTail]
		}
		return framed
	}

	full100 := makeACKFrame(100, 0)
	f, err := v.Validate(full100)
	if err != nil {
		t.Fatalf("valid frame seq=100 rejected: %v", err)
	}
	if f.Sequence != 100 {
		t.Errorf("decoded sequence = %d want 100", f.Sequence)
	}

	if _, err := v.Validate(makeACKFrame(100, 0)); !errors.Is(err, ovf.ErrReplay) {
		t.Fatalf("duplicate seq=100 error = %v, want ErrReplay", err)
	}

	// Malicious truncated-HMAC frame claiming seq=101 must fail hard.
	if _, err := v.Validate(makeACKFrame(101, 1)); !errors.Is(err, ovf.ErrTruncatedAuthTail) {
		t.Fatalf("truncated HMAC error = %v, want ErrTruncatedAuthTail", err)
	}
	if rw.Max() == 101 {
		t.Fatal("replay window advanced to 101 despite truncated auth tail")
	}

	// The complete seq=101 frame must still be fresh.
	if _, err := v.Validate(makeACKFrame(101, 0)); err != nil {
		t.Fatalf("complete seq=101 should be accepted after truncated attempt: %v", err)
	}
	if _, err := v.Validate(makeACKFrame(101, 0)); !errors.Is(err, ovf.ErrReplay) {
		t.Fatalf("second seq=101 error = %v, want ErrReplay", err)
	}
}

// TestValidatorWithoutAuthPolicyEnforcesReplay confirms the pipeline works
// for header-only deployments too.
func TestValidatorWithoutAuthPolicyEnforcesReplay(t *testing.T) {
	rw := ovf.NewReplayWindow(64)
	v := &ovf.Validator{Replay: rw}
	frame := mustEncode(t, ovf.ControlSpec{
		Opcode: ovf.OpcodeControlV1, LocalSession: testSID(7),
		RemoteSession: testSID(8), Sequence: 1, Message: []byte("ping"),
	})
	if _, err := v.Validate(frame); err != nil {
		t.Fatalf("first validate: %v", err)
	}
	if _, err := v.Validate(frame); !errors.Is(err, ovf.ErrReplay) {
		t.Fatalf("replay validate error = %v want ErrReplay", err)
	}

	// A malformed ACK overrun must surface as the parse sentinel, not a panic.
	bad := make([]byte, 40)
	bad[0] = ovf.FirstByte(ovf.OpcodeControlV1, 0)
	bad[13] = 200
	if _, err := v.Validate(bad); !errors.Is(err, ovf.ErrShortAckArray) {
		t.Fatalf("overrun validate error = %v want ErrShortAckArray", err)
	}
}

// TestReplayWindowConcurrent exercises the mutex under parallel use.
func TestReplayWindowConcurrent(t *testing.T) {
	w := ovf.NewReplayWindow(64)
	var wg sync.WaitGroup
	for g := 0; g < 16; g++ {
		wg.Add(1)
		go func(base uint32) {
			defer wg.Done()
			for i := uint32(0); i < 20000; i++ {
				_ = w.Accept(base + i)
			}
		}(uint32(g * 1_000_000))
	}
	wg.Wait()
}
