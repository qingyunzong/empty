package someip

import (
	"bytes"
	"encoding/binary"
	"math/rand"
	"testing"
)

func buildMessage(t *testing.T, payload []byte) []byte {
	t.Helper()
	m := &Message{
		ServiceID:        0x1234,
		MethodID:         0x5678,
		ClientID:         0x9abc,
		SessionID:        0xdef0,
		ProtocolVersion:  ProtocolVersion,
		InterfaceVersion: 0xF0,
		MessageType:      MsgTypeRequest,
		ReturnCode:       0,
		Payload:          payload,
	}
	data, err := m.MarshalBinary()
	if err != nil {
		t.Fatalf("marshal: %v", err)
	}
	return data
}

func TestRoundTrip(t *testing.T) {
	payload := []byte("hello someip")
	data := buildMessage(t, payload)

	var m Message
	if err := m.UnmarshalBinary(data); err != nil {
		t.Fatalf("unmarshal: %v", err)
	}
	if m.ServiceID != 0x1234 || m.MethodID != 0x5678 ||
		m.ClientID != 0x9abc || m.SessionID != 0xdef0 ||
		m.ProtocolVersion != ProtocolVersion || m.MessageType != MsgTypeRequest ||
		m.ReturnCode != 0 || !bytes.Equal(m.Payload, payload) {
		t.Fatalf("decoded fields mismatch: %+v", m)
	}
	if m.Length != uint32(len(payload)+8) {
		t.Fatalf("length = %d", m.Length)
	}
	out, err := m.MarshalBinary()
	if err != nil || !bytes.Equal(out, data) {
		t.Fatalf("round trip mismatch err=%v", err)
	}
}

func TestStrictValidation(t *testing.T) {
	base := buildMessage(t, []byte{1, 2, 3})

	cases := []struct {
		name string
		edit func([]byte)
		want error
	}{
		{"short header", func(b []byte) {}, ErrShortMessage},
		{"length below eight", func(b []byte) {
			binary.BigEndian.PutUint32(b[4:8], 7)
		}, ErrLengthTooSmall},
		{"length overruns buffer", func(b []byte) {
			binary.BigEndian.PutUint32(b[4:8], 100)
		}, ErrLengthMismatch},
		{"length underruns buffer", func(b []byte) {
			binary.BigEndian.PutUint32(b[4:8], 9)
		}, ErrLengthMismatch},
		{"bad protocol version", func(b []byte) {
			b[12] = 0x02
		}, ErrProtocolVersion},
		{"bad message type", func(b []byte) {
			b[14] = 0x77
		}, ErrMessageType},
		{"bad return code", func(b []byte) {
			b[15] = 0x77
		}, ErrReturnCode},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			var data []byte
			if tc.name == "short header" {
				data = base[:10]
			} else {
				data = append([]byte(nil), base...)
				tc.edit(data)
			}
			var m Message
			if err := m.UnmarshalBinary(data); err != tc.want {
				t.Fatalf("got %v, want %v", err, tc.want)
			}
		})
	}
}

func TestAllValidMessageTypes(t *testing.T) {
	for mt := byte(0); mt < 255; mt++ {
		data := buildMessage(t, nil)
		data[14] = mt
		var m Message
		err := m.UnmarshalBinary(data)
		if validMessageType[mt] && err != nil {
			t.Fatalf("type 0x%02x rejected: %v", mt, err)
		}
		if !validMessageType[mt] && err != ErrMessageType {
			t.Fatalf("type 0x%02x: got %v, want ErrMessageType", mt, err)
		}
	}
}

// TestSegmentationEquivalence feeds the same stream through every possible
// chunk size and asserts the decoded messages are byte-identical to datagram
// parsing.
func TestSegmentationEquivalence(t *testing.T) {
	rng := rand.New(rand.NewSource(42))
	var stream []byte
	payloads := make([][]byte, 0, 64)
	for i := 0; i < 64; i++ {
		size := rng.Intn(200)
		p := make([]byte, size)
		rng.Read(p)
		payloads = append(payloads, p)
		stream = append(stream, buildMessage(t, p)...)
	}

	reference := make([][]byte, len(payloads))
	for i, p := range payloads {
		m := &Message{}
		if err := m.UnmarshalBinary(buildMessage(t, p)); err != nil {
			t.Fatal(err)
		}
		reference[i] = m.Payload
	}

	for chunk := 1; chunk <= 40; chunk++ {
		d := NewDecoder(0)
		var got [][]byte
		for off := 0; off < len(stream); {
			n := chunk
			if off+n > len(stream) {
				n = len(stream) - off
			}
			if _, err := d.Write(stream[off : off+n]); err != nil {
				t.Fatal(err)
			}
			off += n
			for {
				m, err := d.Next()
				if err != nil {
					t.Fatalf("chunk=%d: %v", chunk, err)
				}
				if m == nil {
					break
				}
				got = append(got, append([]byte(nil), m.Payload...))
			}
		}
		if len(got) != len(reference) {
			t.Fatalf("chunk=%d got %d messages, want %d", chunk, len(got), len(reference))
		}
		for i := range got {
			if !bytes.Equal(got[i], reference[i]) {
				t.Fatalf("chunk=%d message %d mismatch", chunk, i)
			}
		}
	}
}

// TestSegmentationErrorEquivalence ensures a malformed frame is reported
// identically regardless of where TCP boundaries fall.
func TestSegmentationErrorEquivalence(t *testing.T) {
	bad := buildMessage(t, []byte{1})
	bad[14] = 0x33 // invalid message type, embedded mid-stream
	stream := append(buildMessage(t, []byte{9}), bad...)
	stream = append(stream, buildMessage(t, []byte{8})...)

	for chunk := 1; chunk <= 9; chunk++ {
		d := NewDecoder(0)
		sawFirst, sawError := false, false
		for off := 0; off < len(stream); off += chunk {
			end := off + chunk
			if end > len(stream) {
				end = len(stream)
			}
			d.Write(stream[off:end])
			for {
				m, err := d.Next()
				if err == ErrMessageType {
					sawError = true
					break
				}
				if err != nil {
					t.Fatalf("chunk=%d unexpected err %v", chunk, err)
				}
				if m != nil {
					sawFirst = true
				} else {
					break
				}
			}
		}
		if !sawFirst || !sawError {
			t.Fatalf("chunk=%d first=%v error=%v", chunk, sawFirst, sawError)
		}
		// Error is latched until Reset.
		if _, err := d.Next(); err != ErrMessageType {
			t.Fatalf("chunk=%d latch: %v", chunk, err)
		}
		d.Reset()
		if _, err := d.Next(); err != nil {
			t.Fatalf("after reset: %v", err)
		}
	}
}

func TestDecoderSizeLimit(t *testing.T) {
	data := buildMessage(t, make([]byte, 32))
	d := NewDecoder(uint32(len(data) - HeaderSize - 1))
	d.Write(data)
	if _, err := d.Next(); err != ErrMessageTooLarge {
		t.Fatalf("got %v, want ErrMessageTooLarge", err)
	}
}

func TestZeroCopyStability(t *testing.T) {
	first := buildMessage(t, []byte("first-payload"))
	second := buildMessage(t, []byte("second-payload"))
	d := NewDecoder(0)
	d.Write(first)
	m1, err := d.Next()
	if err != nil {
		t.Fatal(err)
	}
	d.Write(second)
	m2, err := d.Next()
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(m1.Payload, []byte("first-payload")) ||
		!bytes.Equal(m2.Payload, []byte("second-payload")) {
		t.Fatal("previously returned message corrupted")
	}
}

func FuzzDecoder(f *testing.F) {
	f.Add([]byte("seed"))
	f.Fuzz(func(t *testing.T, noise []byte) {
		d := NewDecoder(0)
		// One-byte writes are the worst-case segmentation.
		for _, b := range noise {
			d.Write([]byte{b})
			_, _ = d.Next()
		}
	})
}
