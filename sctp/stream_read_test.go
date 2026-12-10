package sctp

import (
	"bytes"
	"errors"
	"testing"
	"time"
)

func TestFrameDecoderRead(t *testing.T) {
	packets, stream := framedPackets(t)
	decoder := NewFrameDecoder()

	done := make(chan struct{})
	var readErr error
	go func() {
		defer close(done)
		buf := make([]byte, len(packets[0])+16)
		for i := range packets {
			n, err := decoder.Read(buf)
			if err != nil {
				readErr = err
				return
			}
			if !bytes.Equal(buf[:n], packets[i]) {
				readErr = errPacketMismatch
				return
			}
		}
	}()

	// Feed the stream one byte at a time to exercise condvar wake-ups.
	for _, b := range stream {
		if _, err := decoder.Write([]byte{b}); err != nil {
			t.Fatalf("write: %v", err)
		}
	}

	select {
	case <-done:
	case <-time.After(5 * time.Second):
		t.Fatal("blocking Read did not drain all packets")
	}
	if readErr != nil {
		t.Fatalf("read: %v", readErr)
	}

	go func() {
		time.Sleep(20 * time.Millisecond)
		_ = decoder.Close()
	}()
	buf := make([]byte, 256)
	if _, err := decoder.Read(buf); !errors.Is(err, ErrDecoderClosed) {
		t.Fatalf("closed Read err = %v, want ErrDecoderClosed", err)
	}
}

var errPacketMismatch = errors.New("decoded packet mismatch")
