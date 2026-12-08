package sshwire

import (
	"bytes"
	"errors"
	"sync"
	"testing"
)

func TestPollStatusCodes(t *testing.T) {
	frame := buildFrame([]byte{MsgIgnore, 1, 2}, 8)
	r, _ := NewReader(WithBinaryOnly(), WithBlockSize(8), WithBufferSize(256))

	// No data yet: need-data without allocation.
	var pk Packet
	if got := r.Poll(&pk); got != StatusNeedData {
		t.Fatalf("empty stream status=%d", got)
	}

	// A complete frame yields StatusOK and a populated packet.
	_, _ = r.Write(frame)
	if got := r.Poll(&pk); got != StatusOK {
		t.Fatalf("full frame status=%d", got)
	}
	if !bytes.Equal(pk.Payload, []byte{MsgIgnore, 1, 2}) {
		t.Fatalf("payload %v", pk.Payload)
	}
	if got := r.Poll(&pk); got != StatusNeedData {
		t.Fatalf("drained status=%d", got)
	}

	// A structural defect flips to StatusProtocolError and exposes the
	// wrapped sentinel via Err; subsequent polls stay failed.
	bad := buildFrame([]byte{1}, 8)
	bad[4] = 2 // padding_length < 4
	r2, _ := NewReader(WithBinaryOnly(), WithBlockSize(8))
	_, _ = r2.Write(bad)
	if got := r2.Poll(&pk); got != StatusProtocolError {
		t.Fatalf("defect status=%d", got)
	}
	if !errors.Is(r2.Err(), ErrBadPaddingLength) {
		t.Fatalf("err=%v", r2.Err())
	}
	if got := r2.Poll(&pk); got != StatusProtocolError {
		t.Fatalf("failed reader must stay failed, got %d", got)
	}
}

// TestPerDirectionConcurrency exercises the documented usage where each TCP
// direction owns an independent Reader driven concurrently. Run with -race.
func TestPerDirectionConcurrency(t *testing.T) {
	const dirs = 4
	const packets = 200
	var wg sync.WaitGroup
	for d := 0; d < dirs; d++ {
		wg.Add(1)
		go func(seed byte) {
			defer wg.Done()
			r, _ := NewReader(WithBinaryOnly(), WithBlockSize(8), WithBufferSize(4096))
			for i := 0; i < packets; i++ {
				payload := []byte{MsgIgnore, seed, byte(i)}
				frame := buildFrame(payload, 8)
				// Feed in two fragments to exercise reassembly.
				half := len(frame) / 2
				_, _ = r.Write(frame[:half])
				_, _ = r.Write(frame[half:])
				var pk Packet
				if r.Poll(&pk) != StatusOK {
					t.Errorf("dir %d packet %d not ready", seed, i)
					return
				}
				if !bytes.Equal(pk.Payload, payload) {
					t.Errorf("dir %d packet %d mismatch", seed, i)
					return
				}
			}
		}(byte(d + 1))
	}
	wg.Wait()
}

func TestResetAfterFatal(t *testing.T) {
	r, _ := NewReader(WithBinaryOnly())
	bad := []byte{0, 0, 0, 0} // packet_length 0 -> fatal
	_, _ = r.Write(bad)
	var pk Packet
	if r.Poll(&pk) != StatusProtocolError || r.Err() == nil {
		t.Fatal("expected fatal error")
	}
	// Reset must clear the failed state and allow a fresh stream.
	r.Reset()
	good := buildFrame([]byte{MsgNewKeys}, 1)
	_, _ = r.Write(good)
	if r.Poll(&pk) != StatusOK || pk.Type != MsgNewKeys {
		t.Fatalf("reset did not recover: %+v", pk)
	}
}
