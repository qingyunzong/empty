package someip

import (
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
	"testing"
	"time"
)

func tpMessage(payload []byte) *Message {
	return &Message{
		MessageID:        0x8001,
		RequestID:        0x00AA00BB,
		InterfaceVersion: 2,
		MessageType:      MTNotification,
		ReturnCode:       EOk,
		Payload:          payload,
	}
}

// feedSegments feeds every frame and returns all completed messages.
func feedSegments(t *testing.T, d *Decoder, frames [][]byte) []Message {
	t.Helper()
	var out []Message
	for _, f := range frames {
		msgs, err := d.Feed(f)
		if err != nil {
			t.Fatalf("Feed: %v", err)
		}
		out = append(out, msgs...)
	}
	return out
}

func TestTPRoundTrip(t *testing.T) {
	for _, size := range []int{1, 15, 16, 17, 100, 256, 4097} {
		t.Run(fmt.Sprintf("payload=%d", size), func(t *testing.T) {
			payload := make([]byte, size)
			for i := range payload {
				payload[i] = byte(i * 31)
			}
			m := tpMessage(payload)
			frames, err := MarshalTP(m, 64)
			if err != nil {
				t.Fatalf("MarshalTP: %v", err)
			}
			d := NewDecoder()
			got := feedSegments(t, d, frames)
			if len(got) != 1 {
				t.Fatalf("got %d messages, want 1", len(got))
			}
			if got[0].MessageType != MTTPNotification {
				t.Fatalf("message type = %#x, want TP notification", got[0].MessageType)
			}
			if !bytes.Equal(got[0].Payload, payload) {
				t.Fatal("reassembled payload mismatch")
			}
			if got[0].MessageID != m.MessageID || got[0].RequestID != m.RequestID ||
				got[0].InterfaceVersion != m.InterfaceVersion {
				t.Fatal("header fields mismatch")
			}
			if st := d.Stats(); st.ReassemblyBytes != 0 || st.Sessions != 0 {
				t.Fatalf("reassembly state leaked: %+v", st)
			}
		})
	}
}

func TestTPOutOfOrderAndHoles(t *testing.T) {
	payload := bytes.Repeat([]byte{1, 2, 3, 4}, 64) // 256 bytes
	m := tpMessage(payload)
	frames, err := MarshalTP(m, 32)
	if err != nil {
		t.Fatalf("MarshalTP: %v", err)
	}
	if len(frames) != 8 {
		t.Fatalf("got %d segments, want 8", len(frames))
	}
	// Feed in a scrambled order with holes closing late.
	order := []int{3, 0, 7, 1, 5, 2, 6, 4}
	d := NewDecoder()
	var got []Message
	for _, i := range order {
		msgs, err := d.Feed(frames[i])
		if err != nil {
			t.Fatalf("segment %d: %v", i, err)
		}
		got = append(got, msgs...)
	}
	if len(got) != 1 || !bytes.Equal(got[0].Payload, payload) {
		t.Fatalf("reassembly failed: %d messages", len(got))
	}
}

func TestTPInterleavedSessions(t *testing.T) {
	p1 := bytes.Repeat([]byte{0xA1}, 128)
	p2 := bytes.Repeat([]byte{0xB2}, 96)
	m1 := tpMessage(p1)
	m2 := tpMessage(p2)
	m2.RequestID = 0x00AA00CC // distinct session
	f1, _ := MarshalTP(m1, 32)
	f2, _ := MarshalTP(m2, 32)
	d := NewDecoder()
	var got []Message
	// Interleave segments of both sessions.
	for i := 0; i < len(f1) || i < len(f2); i++ {
		if i < len(f1) {
			msgs, err := d.Feed(f1[i])
			if err != nil {
				t.Fatalf("f1[%d]: %v", i, err)
			}
			got = append(got, msgs...)
		}
		if i < len(f2) {
			msgs, err := d.Feed(f2[i])
			if err != nil {
				t.Fatalf("f2[%d]: %v", i, err)
			}
			got = append(got, msgs...)
		}
	}
	if len(got) != 2 {
		t.Fatalf("got %d messages, want 2", len(got))
	}
	byID := map[uint32][]byte{got[0].RequestID: got[0].Payload, got[1].RequestID: got[1].Payload}
	if !bytes.Equal(byID[m1.RequestID], p1) || !bytes.Equal(byID[m2.RequestID], p2) {
		t.Fatal("interleaved sessions cross-contaminated")
	}
}

// tpFrame builds one raw TP segment frame.
func tpFrame(t *testing.T, m *Message, off int, more bool, data []byte) []byte {
	t.Helper()
	tp := uint32(off) & tpOffsetMask
	if more {
		tp |= tpMoreFlag
	}
	seg := *m
	seg.MessageType = m.MessageType.WithTP()
	seg.Payload = make([]byte, 0, TPHeaderSize+len(data))
	var tph [TPHeaderSize]byte
	binary.BigEndian.PutUint32(tph[:], tp)
	seg.Payload = append(seg.Payload, tph[:]...)
	seg.Payload = append(seg.Payload, data...)
	b, err := Marshal(&seg)
	if err != nil {
		t.Fatalf("Marshal: %v", err)
	}
	return b
}

func expectFeedError(t *testing.T, d *Decoder, frame []byte, want error) {
	t.Helper()
	_, err := d.Feed(frame)
	if !errors.Is(err, want) {
		t.Fatalf("got err %v, want %v", err, want)
	}
}

func TestTPOverlapRejected(t *testing.T) {
	m := tpMessage(nil)
	d := NewDecoder()
	if _, err := d.Feed(tpFrame(t, m, 0, true, make([]byte, 32))); err != nil {
		t.Fatalf("first segment: %v", err)
	}
	// Overlaps the tail of the previous segment.
	expectFeedError(t, d, tpFrame(t, m, 16, true, make([]byte, 32)), ErrTPOverlap)
}

func TestTPDuplicateSegmentRejected(t *testing.T) {
	m := tpMessage(nil)
	d := NewDecoder()
	f := tpFrame(t, m, 0, true, make([]byte, 16))
	if _, err := d.Feed(f); err != nil {
		t.Fatalf("first segment: %v", err)
	}
	expectFeedError(t, d, f, ErrTPOverlap)
}

func TestTPMisalignedSegmentRejected(t *testing.T) {
	m := tpMessage(nil)
	d := NewDecoder()
	// Non-final segment of 20 bytes is not 16-byte aligned.
	expectFeedError(t, d, tpFrame(t, m, 0, true, make([]byte, 20)), ErrTPMisaligned)
}

func TestTPOutOfRangeRejected(t *testing.T) {
	m := tpMessage(nil)
	d := NewDecoder()
	// Final segment announces total = 32.
	if _, err := d.Feed(tpFrame(t, m, 16, false, make([]byte, 16))); err != nil {
		t.Fatalf("final segment: %v", err)
	}
	// Segment beyond the announced total.
	expectFeedError(t, d, tpFrame(t, m, 32, true, make([]byte, 16)), ErrTPOutOfRange)
}

func TestTPConflictingTotalsRejected(t *testing.T) {
	m := tpMessage(nil)
	d := NewDecoder()
	// Final segment announces total = 32 but leaves a hole.
	if _, err := d.Feed(tpFrame(t, m, 16, false, make([]byte, 16))); err != nil {
		t.Fatalf("final segment: %v", err)
	}
	// A second final segment announcing a different total.
	expectFeedError(t, d, tpFrame(t, m, 0, false, make([]byte, 16)), ErrTPInconsistent)
}

func TestTPHugeOffsetRejected(t *testing.T) {
	m := tpMessage(nil)
	d := NewDecoder(WithMemoryLimit(1 << 20))
	// Offset far beyond the memory limit: hole bomb.
	expectFeedError(t, d, tpFrame(t, m, 2<<20, true, make([]byte, 16)), ErrBufferLimit)
}

func TestTPInconsistentHeaderRejected(t *testing.T) {
	m := tpMessage(nil)
	d := NewDecoder()
	if _, err := d.Feed(tpFrame(t, m, 0, true, make([]byte, 16))); err != nil {
		t.Fatalf("first segment: %v", err)
	}
	other := tpMessage(nil)
	other.InterfaceVersion = 9 // same session key, different header
	expectFeedError(t, d, tpFrame(t, other, 16, false, make([]byte, 4)), ErrTPInconsistent)
}

func TestTPReservedBitsRejected(t *testing.T) {
	m := tpMessage(nil)
	f := tpFrame(t, m, 0, true, make([]byte, 16))
	// Set a reserved bit inside the TP header (byte 16..19 of frame).
	f[HeaderSize+3] |= 0x04
	d := NewDecoder()
	expectFeedError(t, d, f, ErrTPReservedBits)
}

func TestTPEmptySegmentRejected(t *testing.T) {
	m := tpMessage(nil)
	d := NewDecoder()
	expectFeedError(t, d, tpFrame(t, m, 0, true, nil), ErrTPEmptySegment)
}

func TestTPShortSegmentRejected(t *testing.T) {
	// TP message whose payload is smaller than the TP header.
	seg := tpMessage(nil)
	seg.MessageType = seg.MessageType.WithTP()
	seg.Payload = []byte{0x00, 0x00}
	b, err := Marshal(seg)
	if err != nil {
		t.Fatalf("Marshal: %v", err)
	}
	d := NewDecoder()
	expectFeedError(t, d, b, ErrTPSegmentShort)
}

func TestTPSessionTimeout(t *testing.T) {
	now := time.Unix(1_700_000_000, 0)
	d := NewDecoder(
		WithClock(func() time.Time { return now }),
		WithSessionTimeout(time.Second),
	)
	m := tpMessage(nil)
	if _, err := d.Feed(tpFrame(t, m, 0, true, make([]byte, 64))); err != nil {
		t.Fatalf("segment: %v", err)
	}
	if st := d.Stats(); st.Sessions != 1 || st.ReassemblyBytes != 64 {
		t.Fatalf("unexpected stats: %+v", st)
	}
	now = now.Add(2 * time.Second)
	if _, err := d.Feed(nil); err != nil {
		t.Fatalf("reap feed: %v", err)
	}
	st := d.Stats()
	if st.Sessions != 0 || st.ReassemblyBytes != 0 || st.TPExpired != 1 {
		t.Fatalf("session not reaped: %+v", st)
	}
	// A fresh session with the same key works again.
	payload := bytes.Repeat([]byte{9}, 32)
	frames, _ := MarshalTP(tpMessage(payload), 32)
	got := feedSegments(t, d, frames)
	if len(got) != 1 || !bytes.Equal(got[0].Payload, payload) {
		t.Fatal("session did not restart after timeout")
	}
}

func TestTPNeverEndingMoreFlagIsBounded(t *testing.T) {
	const limit = 64 << 10
	d := NewDecoder(WithMemoryLimit(limit))
	m := tpMessage(nil)
	seg := tpFrame(t, m, 0, true, make([]byte, 1024))
	var err error
	fed := 0
	for i := 0; i < 1000; i++ {
		// Rewrite the offset field of the TP header for each segment.
		binary.BigEndian.PutUint32(seg[HeaderSize:HeaderSize+TPHeaderSize],
			(uint32(i*1024)&tpOffsetMask)|tpMoreFlag)
		if _, err = d.Feed(seg); err != nil {
			break
		}
		fed++
		st := d.Stats()
		if st.ReassemblyBytes+st.PendingBytes > limit {
			t.Fatalf("memory limit violated: %+v", st)
		}
	}
	if !errors.Is(err, ErrBufferLimit) {
		t.Fatalf("got err %v after %d segments, want ErrBufferLimit", err, fed)
	}
	if fed == 0 || fed >= 1000 {
		t.Fatalf("unexpected segments accepted before limit: %d", fed)
	}
}

func TestTPTooManySessions(t *testing.T) {
	d := NewDecoder(WithMaxSessions(2))
	for i := 0; i < 2; i++ {
		m := tpMessage(nil)
		m.RequestID = uint32(i + 1)
		if _, err := d.Feed(tpFrame(t, m, 0, true, make([]byte, 16))); err != nil {
			t.Fatalf("session %d: %v", i, err)
		}
	}
	m := tpMessage(nil)
	m.RequestID = 99
	expectFeedError(t, d, tpFrame(t, m, 0, true, make([]byte, 16)), ErrTooManySessions)
}

func TestMarshalTPValidation(t *testing.T) {
	if _, err := MarshalTP(tpMessage([]byte("x")), 20); !errors.Is(err, ErrTPSegmentSize) {
		t.Fatalf("segment size: %v", err)
	}
	if _, err := MarshalTP(tpMessage(nil), 16); !errors.Is(err, ErrTPEmptyPayload) {
		t.Fatalf("empty payload: %v", err)
	}
	bad := tpMessage([]byte("x"))
	bad.ReturnCode = ENotOk // illegal on notification
	if _, err := MarshalTP(bad, 16); !errors.Is(err, ErrReturnCode) {
		t.Fatalf("return code: %v", err)
	}
}

func TestDefaultMemoryLimit(t *testing.T) {
	if got := NewDecoder().MemoryLimit(); got != DefaultMemoryLimit {
		t.Fatalf("default memory limit = %d, want %d", got, DefaultMemoryLimit)
	}
	if DefaultMemoryLimit > 4<<20 {
		t.Fatalf("default memory limit exceeds 4 MiB: %d", DefaultMemoryLimit)
	}
}
