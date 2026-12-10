package framecodec

import (
	"bytes"
	"testing"
	"time"
)

const throughputFloor = 400_000

func TestFrameRelayThroughputFloor(t *testing.T) {
	if testing.Short() {
		t.Skip("throughput floor skipped in short mode")
	}

	frameBytes, err := EncodeFrameRelaySNAP(0x123, [3]byte{0x00, 0x80, 0xC2}, 1, bytes.Repeat([]byte{0xA5}, 64))
	if err != nil {
		t.Fatal(err)
	}

	const frames = 1_000_000
	started := time.Now()
	var sink uint16
	for i := 0; i < frames; i++ {
		frame, err := DecodeFrameRelay(frameBytes)
		if err != nil {
			t.Fatal(err)
		}
		sink ^= frame.Address.DLCI
	}
	elapsed := time.Since(started)
	if sink == ^uint16(0) {
		t.Log("unreachable sink value")
	}

	limit := time.Duration(frames) * time.Second / throughputFloor
	if elapsed > limit {
		t.Fatalf("decoded %d frames in %v, below %d frames/s", frames, elapsed, throughputFloor)
	}
}

func TestAAL5ThroughputFloor(t *testing.T) {
	if testing.Short() {
		t.Skip("throughput floor skipped in short mode")
	}

	pduBytes, err := EncodeAAL5(bytes.Repeat([]byte{0x5A}, 64))
	if err != nil {
		t.Fatal(err)
	}

	const frames = 1_000_000
	started := time.Now()
	var sink uint16
	for i := 0; i < frames; i++ {
		pdu, err := DecodeAAL5(pduBytes)
		if err != nil {
			t.Fatal(err)
		}
		sink ^= pdu.Trailer.Length
	}
	elapsed := time.Since(started)
	if sink == ^uint16(0) {
		t.Log("unreachable sink value")
	}

	limit := time.Duration(frames) * time.Second / throughputFloor
	if elapsed > limit {
		t.Fatalf("decoded %d PDUs in %v, below %d frames/s", frames, elapsed, throughputFloor)
	}
}
