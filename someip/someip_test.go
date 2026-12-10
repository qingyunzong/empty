package someip

import (
	"bytes"
	"encoding/binary"
	"errors"
	"math/rand"
	"testing"
)

func notif(id uint32, payload []byte) *Message {
	return &Message{
		MessageID:        id,
		RequestID:        0x00010001,
		InterfaceVersion: 1,
		MessageType:      MTNotification,
		ReturnCode:       EOk,
		Payload:          payload,
	}
}

func decodeAll(t *testing.T, stream []byte) ([]Message, error) {
	t.Helper()
	d := NewDecoder()
	msgs, err := d.Feed(stream)
	return msgs, err
}

func TestRoundTrip(t *testing.T) {
	msgs := []*Message{
		notif(0x1001, nil),
		notif(0x1002, []byte{0xAA}),
		{MessageID: 0x2000, RequestID: 0x01020304, InterfaceVersion: 3,
			MessageType: MTRequest, ReturnCode: EOk, Payload: bytes.Repeat([]byte{7}, 4096)},
		{MessageID: 0x2001, RequestID: 0x01020304, InterfaceVersion: 1,
			MessageType: MTResponse, ReturnCode: EOk, Payload: []byte("ok")},
		{MessageID: 0x2002, RequestID: 0x01020304, InterfaceVersion: 1,
			MessageType: MTResponse, ReturnCode: MaxReturnCode, Payload: []byte("rc")},
		{MessageID: 0x2003, RequestID: 0x01020304, InterfaceVersion: 1,
			MessageType: MTError, ReturnCode: ENotOk, Payload: nil},
		{MessageID: 0x2004, RequestID: 0x01020304, InterfaceVersion: 1,
			MessageType: MTRequestNoReturn, ReturnCode: EOk, Payload: []byte("x")},
	}
	var stream []byte
	for _, m := range msgs {
		b, err := Marshal(m)
		if err != nil {
			t.Fatalf("Marshal: %v", err)
		}
		stream = append(stream, b...)
	}
	got, err := decodeAll(t, stream)
	if err != nil {
		t.Fatalf("Feed: %v", err)
	}
	if len(got) != len(msgs) {
		t.Fatalf("got %d messages, want %d", len(got), len(msgs))
	}
	for i, m := range msgs {
		if got[i].MessageID != m.MessageID || got[i].RequestID != m.RequestID ||
			got[i].InterfaceVersion != m.InterfaceVersion ||
			got[i].MessageType != m.MessageType || got[i].ReturnCode != m.ReturnCode ||
			!bytes.Equal(got[i].Payload, m.Payload) {
			t.Fatalf("message %d mismatch: got %+v want %+v", i, got[i], *m)
		}
	}
}

func TestAppendTo(t *testing.T) {
	m := notif(0x42, []byte("payload"))
	buf := make([]byte, 0, 64)
	buf = append(buf, 0xFF) // pre-existing data must be preserved
	out, err := m.AppendTo(buf)
	if err != nil {
		t.Fatalf("AppendTo: %v", err)
	}
	if out[0] != 0xFF {
		t.Fatal("AppendTo clobbered existing data")
	}
	b, _ := Marshal(m)
	if !bytes.Equal(out[1:], b) {
		t.Fatal("AppendTo differs from Marshal")
	}
}

// mutateFrame returns a valid frame with fn applied to its raw bytes.
func mutateFrame(t *testing.T, m *Message, fn func(b []byte)) []byte {
	t.Helper()
	b, err := Marshal(m)
	if err != nil {
		t.Fatalf("Marshal: %v", err)
	}
	fn(b)
	return b
}

func TestRejectMalformed(t *testing.T) {
	base := notif(0x1001, []byte("hello"))
	cases := []struct {
		name string
		make func() []byte
		want error
	}{
		{"length below minimum", func() []byte {
			return mutateFrame(t, base, func(b []byte) { binary.BigEndian.PutUint32(b[4:8], 7) })
		}, ErrLengthTooSmall},
		{"length zero", func() []byte {
			return mutateFrame(t, base, func(b []byte) { binary.BigEndian.PutUint32(b[4:8], 0) })
		}, ErrLengthTooSmall},
		{"huge length", func() []byte {
			return mutateFrame(t, base, func(b []byte) { binary.BigEndian.PutUint32(b[4:8], 0xFFFFFFFF) })
		}, ErrFrameTooLarge},
		{"bad protocol version", func() []byte {
			return mutateFrame(t, base, func(b []byte) { b[12] = 0x02 })
		}, ErrProtocolVersion},
		{"unknown message type", func() []byte {
			return mutateFrame(t, base, func(b []byte) { b[14] = 0x7F })
		}, ErrMessageType},
		{"return code out of range", func() []byte {
			m := &Message{MessageID: 1, RequestID: 1, MessageType: MTResponse, ReturnCode: EOk, Payload: []byte("p")}
			return mutateFrame(t, m, func(b []byte) { b[15] = 0x60 })
		}, ErrReturnCode},
		{"nonzero return code on request", func() []byte {
			return mutateFrame(t, base, func(b []byte) { b[15] = 0x01 })
		}, ErrReturnCode},
		{"E_OK on error message", func() []byte {
			return mutateFrame(t, base, func(b []byte) { b[14] = byte(MTError) })
		}, ErrReturnCode},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			frame := tc.make()
			d := NewDecoder()
			msgs, err := d.Feed(frame)
			if !errors.Is(err, tc.want) {
				t.Fatalf("got err %v, want %v", err, tc.want)
			}
			var serr *Error
			if !errors.As(err, &serr) {
				t.Fatalf("error is %T, want *Error", err)
			}
			if serr.Offset != 0 {
				t.Fatalf("offset = %d, want 0", serr.Offset)
			}
			if len(msgs) != 0 {
				t.Fatalf("unexpected messages: %d", len(msgs))
			}
			// Decoder is failed: subsequent feeds return the same error.
			if _, err2 := d.Feed(frame); !errors.Is(err2, tc.want) {
				t.Fatalf("sticky error = %v, want %v", err2, tc.want)
			}
			// Buffers were released.
			if st := d.Stats(); st.PendingBytes != 0 || st.ReassemblyBytes != 0 {
				t.Fatalf("buffers not released: %+v", st)
			}
		})
	}
}

func TestErrorOffsetAfterValidFrames(t *testing.T) {
	good, _ := Marshal(notif(0x1, []byte("abcd")))
	bad := mutateFrame(t, notif(0x2, nil), func(b []byte) { b[12] = 0xEE })
	stream := append(append([]byte{}, good...), good...)
	stream = append(stream, bad...)
	d := NewDecoder()
	msgs, err := d.Feed(stream)
	if !errors.Is(err, ErrProtocolVersion) {
		t.Fatalf("err = %v", err)
	}
	var serr *Error
	errors.As(err, &serr)
	if want := int64(2 * len(good)); serr.Offset != want {
		t.Fatalf("offset = %d, want %d", serr.Offset, want)
	}
	if len(msgs) != 2 {
		t.Fatalf("got %d messages before error, want 2", len(msgs))
	}
}

func TestPartialHeaderIsNotAnError(t *testing.T) {
	b, _ := Marshal(notif(0x9, []byte("data")))
	d := NewDecoder()
	for i := 1; i < len(b); i++ {
		msgs, err := d.Feed(b[:i])
		if err != nil {
			t.Fatalf("prefix %d: unexpected error %v", i, err)
		}
		if len(msgs) != 0 {
			t.Fatalf("prefix %d: unexpected message", i)
		}
		d = NewDecoder()
	}
}

func TestRandomGarbageNeverPanics(t *testing.T) {
	rng := rand.New(rand.NewSource(42))
	for i := 0; i < 2000; i++ {
		n := 1 + rng.Intn(256)
		buf := make([]byte, n)
		rng.Read(buf)
		d := NewDecoder()
		func() {
			defer func() {
				if r := recover(); r != nil {
					t.Fatalf("panic on random input: %v", r)
				}
			}()
			// Feed in random chunks.
			for len(buf) > 0 {
				c := 1 + rng.Intn(len(buf))
				d.Feed(buf[:c])
				buf = buf[c:]
			}
		}()
	}
}

func FuzzDecode(f *testing.F) {
	b, _ := Marshal(notif(0x1, []byte("seed")))
	f.Add(b)
	f.Add([]byte{0, 0, 0, 1, 0, 0, 0, 3})
	f.Fuzz(func(t *testing.T, data []byte) {
		d := NewDecoder()
		for len(data) > 0 {
			c := 1
			if len(data) > 1 {
				c = 1 + int(data[0])%len(data)
			}
			msgs, err := d.Feed(data[:c])
			if err != nil {
				return
			}
			for _, m := range msgs {
				if err := m.Validate(); err != nil {
					t.Fatalf("decoder emitted invalid message: %v", err)
				}
			}
			data = data[c:]
		}
	})
}
