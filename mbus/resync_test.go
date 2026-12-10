package mbus

import "testing"

func TestChainedResyncDropsNoBytes(t *testing.T) {
	// Three corrupt long frames back-to-back, each failing on its second L
	// byte, followed by a valid control frame that must survive.
	stream := []byte{
		0x68, 0x05, 0x06, // bad L pair; 0x06 is reprocessed (junk), then
		0x68, 0x07, 0x08, // another bad L pair; 0x08 reprocessed, then
		0x68, 0x09, 0x0A, // another bad L pair; 0x0A reprocessed
		CharSingle, // must still be delivered exactly once
	}

	events := feedBytes(t, stream)
	var controls, errs int
	for _, ev := range events {
		if ev.isErr {
			errs++
			continue
		}
		if ev.typ == FrameControl {
			controls++
		}
	}
	if errs < 3 {
		t.Fatalf("want at least 3 structural errors, got %d", errs)
	}
	if controls != 1 {
		t.Fatalf("want exactly 1 surviving control frame, got %d", controls)
	}

	// The same sequence delivered one byte at a time vs. in one Write must
	// already be covered by equivalence tests; verify stats bookkeeping.
	d := NewDecoder()
	if _, err := d.Write(stream); err != nil {
		t.Fatal(err)
	}
	if got := d.Stats().Bytes; got != int64(len(stream)) {
		t.Fatalf("byte counter = %d, want %d", got, len(stream))
	}
}

func TestTruncatedStreamIsPartial(t *testing.T) {
	raw, _ := MarshalFrame(FrameLong, []byte{0x53, 0x01, 0x04, 0x06, 0xAA})
	for _, cut := range []int{1, 2, 3, 4, len(raw) - 1} {
		d, c := newCollectingDecoder()
		if _, err := d.Write(raw[:cut]); err != nil {
			t.Fatal(err)
		}
		if len(c.events) != 0 {
			t.Fatalf("cut=%d produced premature events: %+v", cut, c.events)
		}
		// Feeding the remainder completes the frame.
		if _, err := d.Write(raw[cut:]); err != nil {
			t.Fatal(err)
		}
		if len(c.events) != 1 || c.events[0].isErr {
			t.Fatalf("cut=%d failed to complete frame: %+v", cut, c.events)
		}
	}
}
