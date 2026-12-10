package someip

import (
	"bytes"
	"errors"
	"math/rand"
	"testing"
)

// buildMixedStream builds a stream of plain messages interleaved with
// two TP sessions. If corrupt is true, a frame with a bad protocol
// version is appended; its offset is returned.
func buildMixedStream(t *testing.T, corrupt bool) (stream []byte, corruptOff int64) {
	t.Helper()
	add := func(m *Message) {
		b, err := Marshal(m)
		if err != nil {
			t.Fatalf("Marshal: %v", err)
		}
		stream = append(stream, b...)
	}
	p1 := bytes.Repeat([]byte{0x11}, 200)
	p2 := bytes.Repeat([]byte{0x22}, 144)
	m1 := tpMessage(p1)
	m2 := tpMessage(p2)
	m2.RequestID = 0x00AA00DD
	f1, err := MarshalTP(m1, 48)
	if err != nil {
		t.Fatalf("MarshalTP: %v", err)
	}
	f2, err := MarshalTP(m2, 48)
	if err != nil {
		t.Fatalf("MarshalTP: %v", err)
	}
	add(notif(0x5001, []byte("first")))
	for i := 0; i < len(f1) || i < len(f2); i++ {
		if i < len(f1) {
			stream = append(stream, f1[i]...)
		}
		add(notif(uint32(0x6000+i), []byte{byte(i)}))
		if i < len(f2) {
			stream = append(stream, f2[i]...)
		}
	}
	add(notif(0x5002, nil))
	if corrupt {
		corruptOff = int64(len(stream))
		bad, _ := Marshal(notif(0x5003, []byte("bad")))
		bad[12] = 0x77 // invalid protocol version
		stream = append(stream, bad...)
		// Trailing valid data must never be decoded after the error.
		add(notif(0x5004, []byte("unreachable")))
	}
	return stream, corruptOff
}

type decodeResult struct {
	msgs   []Message
	err    error
	offset int64
}

func feedInChunks(stream []byte, chunks func(remaining int) int) decodeResult {
	d := NewDecoder()
	var res decodeResult
	for pos := 0; pos < len(stream); {
		n := chunks(len(stream) - pos)
		if n < 1 {
			n = 1
		}
		if n > len(stream)-pos {
			n = len(stream) - pos
		}
		msgs, err := d.Feed(stream[pos : pos+n])
		pos += n
		res.msgs = append(res.msgs, msgs...)
		if err != nil {
			if res.err == nil {
				res.err = err
				var serr *Error
				if errors.As(err, &serr) {
					res.offset = serr.Offset
				}
			}
		}
	}
	return res
}

func resultsEqual(t *testing.T, a, b decodeResult) {
	t.Helper()
	if len(a.msgs) != len(b.msgs) {
		t.Fatalf("message count differs: %d vs %d", len(a.msgs), len(b.msgs))
	}
	for i := range a.msgs {
		x, y := a.msgs[i], b.msgs[i]
		if x.MessageID != y.MessageID || x.RequestID != y.RequestID ||
			x.InterfaceVersion != y.InterfaceVersion || x.MessageType != y.MessageType ||
			x.ReturnCode != y.ReturnCode || !bytes.Equal(x.Payload, y.Payload) {
			t.Fatalf("message %d differs:\n%+v\n%+v", i, x, y)
		}
	}
	if (a.err == nil) != (b.err == nil) {
		t.Fatalf("error presence differs: %v vs %v", a.err, b.err)
	}
	if a.err != nil {
		var ea, eb *Error
		if !errors.As(a.err, &ea) || !errors.As(b.err, &eb) {
			t.Fatalf("errors are not *Error: %v / %v", a.err, b.err)
		}
		if ea.Err != eb.Err {
			t.Fatalf("errors differ: %v vs %v", a.err, b.err)
		}
		if a.offset != b.offset {
			t.Fatalf("error offsets differ: %d vs %d", a.offset, b.offset)
		}
	}
}

func TestFeedingEquivalence(t *testing.T) {
	for _, corrupt := range []bool{false, true} {
		name := "clean"
		if corrupt {
			name = "corrupt"
		}
		t.Run(name, func(t *testing.T) {
			stream, corruptOff := buildMixedStream(t, corrupt)
			whole := feedInChunks(stream, func(int) int { return len(stream) })
			if corrupt {
				if !errors.Is(whole.err, ErrProtocolVersion) {
					t.Fatalf("err = %v, want ErrProtocolVersion", whole.err)
				}
				if whole.offset != corruptOff {
					t.Fatalf("error offset = %d, want %d", whole.offset, corruptOff)
				}
			} else if whole.err != nil {
				t.Fatalf("unexpected error: %v", whole.err)
			}

			bytewise := feedInChunks(stream, func(int) int { return 1 })
			resultsEqual(t, whole, bytewise)

			for seed := int64(1); seed <= 5; seed++ {
				rng := rand.New(rand.NewSource(seed))
				random := feedInChunks(stream, func(remaining int) int {
					return 1 + rng.Intn(997)
				})
				resultsEqual(t, whole, random)
			}
		})
	}
}
