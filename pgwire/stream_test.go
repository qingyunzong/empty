package pgwire

import (
	"bytes"
	"errors"
	"math/rand"
	"testing"
)

func TestStreamChunkEquivalence(t *testing.T) {
	stream := bytes.Join([][]byte{
		labeledFrame(nil, TagQuery, []byte("SELECT 1\x00")),
		labeledFrame(nil, TagBind, []byte{0, 0, 0, 0}),
		labeledFrame(nil, TagSync, nil),
		labeledFrame(nil, TagCopyData, []byte("payload")),
	}, nil)

	var whole Stream
	whole.Phase = PhaseNormal
	if err := whole.Write(stream); err != nil {
		t.Fatal(err)
	}
	var want []seqItem
	for whole.Scan() {
		if err := whole.Err(); err != nil {
			t.Fatal(err)
		}
		f := whole.Frame()
		want = append(want, seqItem{tag: f.Tag, kind: f.Kind, data: append([]byte(nil), f.Payload...)})
	}

	rng := rand.New(rand.NewSource(11))
	for iter := 0; iter < 100; iter++ {
		var s Stream
		s.Phase = PhaseNormal
		var got []seqItem
		pos := 0
		for pos < len(stream) {
			end := pos + rng.Intn(5) + 1
			if end > len(stream) {
				end = len(stream)
			}
			if err := s.Write(stream[pos:end]); err != nil {
				t.Fatal(err)
			}
			for s.Scan() {
				if err := s.Err(); err != nil {
					t.Fatal(err)
				}
				f := s.Frame()
				got = append(got, seqItem{tag: f.Tag, kind: f.Kind, data: append([]byte(nil), f.Payload...)})
			}
			pos = end
		}
		assertSeqEqual(t, want, got)
	}
}

func TestStreamOversizeAndHardError(t *testing.T) {
	// Oversize labelled frame followed by a good frame.
	big := make([]byte, 24)
	big[0] = 'D'
	big[1], big[2], big[3], big[4] = 0, 0, 0, 23 // total 24 > 16
	good := labeledFrame(nil, TagSync, nil)
	stream := append(big, good...)

	var s Stream
	s.Phase = PhaseNormal
	s.MaxFrameSize = 16
	if err := s.Write(stream); err != nil {
		t.Fatal(err)
	}
	if !s.Scan() {
		t.Fatal("expected oversize event")
	}
	if !errors.Is(s.Err(), ErrFrameTooLarge) {
		t.Fatalf("want oversize, got %v", s.Err())
	}
	if !s.Scan() || s.Err() != nil || s.Frame().Tag != TagSync {
		t.Fatalf("resume after drain failed: %+v err=%v", s.Frame(), s.Err())
	}
	if s.Scan() {
		t.Fatal("expected exhaustion")
	}
	if err := s.InputEOF(); err != nil {
		t.Fatalf("clean EOF: %v", err)
	}

	// Hard error: length < 4.
	var s2 Stream
	s2.Phase = PhaseNormal
	if err := s2.Write([]byte{'Q', 0, 0, 0, 2}); err != nil {
		t.Fatal(err)
	}
	if s2.Scan() {
		t.Fatal("hard error must stop Scan")
	}
	if !errors.Is(s2.Err(), ErrBadLength) || !IsFatal(s2.HardErr()) {
		t.Fatalf("want hard ErrBadLength, got %v", s2.Err())
	}
	s2.Reset()
	if err := s2.Write(good); err != nil {
		t.Fatal(err)
	}
	if !s2.Scan() || s2.Frame().Tag != TagSync {
		t.Fatal("parser did not recover after Reset")
	}
}

func TestStreamStartupNegotiation(t *testing.T) {
	ssl := startupFrame([]byte{0x04, 0xd2, 0x16, 0x2f})
	stream := append(ssl, Negotiation(NegotiateNo)...)

	var s Stream
	s.Phase = PhaseStartup
	// Byte-at-a-time to force retained buffering and ownership transitions.
	for i := 0; i < len(stream); i++ {
		if err := s.Write(stream[i : i+1]); err != nil {
			t.Fatal(err)
		}
	}
	if !s.Scan() {
		t.Fatal("missing startup frame")
	}
	f := s.Frame()
	if f.Kind != KindStartup || f.StartupCode() != SSLRequestCode {
		t.Fatalf("bad ssl frame: %+v", f)
	}
	if !s.Scan() {
		t.Fatal("missing negotiation frame")
	}
	f = s.Frame()
	if f.Kind != KindNegotiation || f.Payload[0] != NegotiateNo {
		t.Fatalf("bad negotiation: %+v", f)
	}
}

func TestStreamNoStallOnTruncationThenMore(t *testing.T) {
	// A frame split across many writes must never wedge the state machine.
	full := labeledFrame(nil, TagReadyForQuery, []byte("I"))
	var s Stream
	s.Phase = PhaseNormal
	for i := 0; i < len(full); i++ {
		if err := s.Write(full[i : i+1]); err != nil {
			t.Fatal(err)
		}
		if i < len(full)-1 && s.Scan() {
			t.Fatalf("frame completed early at byte %d", i)
		}
	}
	if !s.Scan() {
		t.Fatal("frame never completed")
	}
	f := s.Frame()
	if f.Tag != TagReadyForQuery || string(f.Payload) != "I" {
		t.Fatalf("bad frame: %+v", f)
	}
}

func TestStreamRetainedBytesSurviveCallerReuse(t *testing.T) {
	// First frame is complete; second frame arrives split and the caller
	// reuses the same scratch slice between writes.
	first := labeledFrame(nil, TagSync, nil)
	secondHead := labeledFrame(nil, TagQuery, []byte("Q\x00"))[:7]

	var s Stream
	s.Phase = PhaseNormal
	scratch := make([]byte, 64)
	copy(scratch, first)
	if err := s.Write(scratch[:len(first)]); err != nil {
		t.Fatal(err)
	}
	if !s.Scan() || s.Frame().Tag != TagSync {
		t.Fatal("first frame")
	}

	// Reuse scratch: deliver a partial second frame, then mutate scratch.
	for i := range scratch {
		scratch[i] = 0xff
	}
	copy(scratch, secondHead)
	if err := s.Write(scratch[:len(secondHead)]); err != nil {
		t.Fatal(err)
	}
	for i := range scratch {
		scratch[i] = 0x00
	}

	// Deliver the remaining bytes of the second frame.
	full := labeledFrame(nil, TagQuery, []byte("Q\x00"))
	rest := full[len(secondHead):]
	if err := s.Write(rest); err != nil {
		t.Fatal(err)
	}
	if !s.Scan() {
		t.Fatal("second frame never completed after buffer reuse")
	}
	f := s.Frame()
	if f.Tag != TagQuery || string(f.Payload) != "Q\x00" {
		t.Fatalf("corrupted retained frame: %+v payload=%q", f, f.Payload)
	}
}

func TestStreamPhaseSwitch(t *testing.T) {
	// Startup frame, then switch to normal framing mid-stream.
	startup := startupFrame([]byte{0, 3, 0, 0, 'u', 0, 0})
	normal := labeledFrame(nil, TagReadyForQuery, []byte("I"))

	var s Stream
	s.Phase = PhaseStartup
	if err := s.Write(startup); err != nil {
		t.Fatal(err)
	}
	if !s.Scan() || s.Frame().Kind != KindStartup {
		t.Fatal("startup frame")
	}

	s.Phase = PhaseNormal
	if err := s.Write(normal); err != nil {
		t.Fatal(err)
	}
	if !s.Scan() {
		t.Fatal("normal frame after phase switch")
	}
	f := s.Frame()
	if f.Kind != KindLabeled || f.Tag != TagReadyForQuery {
		t.Fatalf("unexpected frame after switch: %+v", f)
	}
}
