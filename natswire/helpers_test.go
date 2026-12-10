package natswire

import (
	"bytes"
	"testing"
)

func mustDecoder(t *testing.T, cfg Config) *Decoder {
	t.Helper()
	dec, err := NewDecoder(cfg)
	if err != nil {
		t.Fatalf("NewDecoder: %v", err)
	}
	return dec
}

func newDecoder(cfg Config) *Decoder {
	dec, err := NewDecoder(cfg)
	if err != nil {
		panic(err)
	}
	return dec
}

func decodeOne(t *testing.T, wire []byte) *Message {
	t.Helper()
	frames, err := DecodeAll(wire, DefaultConfig())
	if err != nil {
		t.Fatalf("decode %q: %v", wire, err)
	}
	if len(frames) != 1 {
		t.Fatalf("got %d frames, want 1", len(frames))
	}
	return frames[0]
}

func decodeWith(t *testing.T, dec *Decoder, wire []byte) *Message {
	t.Helper()
	var out *Message
	if err := dec.Feed(wire, func(m *Message) { out = m.Clone() }); err != nil {
		t.Fatalf("feed: %v", err)
	}
	if out == nil {
		t.Fatal("no frame emitted")
	}
	return out
}

// collect feeds chunks through a fresh decoder and returns cloned frames
// plus any terminal error.
func collect(cfg Config, chunks [][]byte) ([]*Message, *ProtocolError) {
	dec := newDecoder(cfg)
	var frames []*Message
	var feedErr error
	for _, chunk := range chunks {
		feedErr = dec.Feed(chunk, func(m *Message) { frames = append(frames, m.Clone()) })
		if feedErr != nil {
			break
		}
	}
	var pe *ProtocolError
	if feedErr != nil {
		if !asProtocolError(feedErr, &pe) {
			panic(feedErr)
		}
	}
	return frames, pe
}

func asProtocolError(err error, pe **ProtocolError) bool {
	for err != nil {
		if p, ok := err.(*ProtocolError); ok {
			*pe = p
			return true
		}
		type unwrapper interface{ Unwrap() error }
		u, ok := err.(unwrapper)
		if !ok {
			return false
		}
		err = u.Unwrap()
	}
	return false
}

func buildMixedStream(t testing.TB, frames int) []byte {
	t.Helper()
	header := []byte("NATS/1.0 200 OK\r\nK: v\r\n\r\n")
	patterns := []*Message{
		{Op: OpConnect, JSON: []byte(`{"verbose":false}`)},
		{Op: OpInfo, JSON: []byte(`{"server_id":"n1"}`)},
		{Op: OpPub, Subject: "foo.bar", Reply: "inbox.1", Data: []byte("hello")},
		{Op: OpHPub, Subject: "foo", Reply: "inbox.2", HeaderLen: len(header),
			Data: append(append([]byte(nil), header...), []byte("body")...)},
		{Op: OpSub, Subject: "foo.*", Reply: "workers", SID: "sid"},
		{Op: OpUnsub, SID: "sid", HasMax: true, MaxMsgs: 7},
		{Op: OpMsg, Subject: "foo.bar", Reply: "inbox.3", Data: []byte{}},
		{Op: OpHMsg, Subject: "foo.bar", Reply: "inbox.3", HeaderLen: len(header),
			Data: append(append([]byte(nil), header...), []byte("z")...)},
		{Op: OpPing},
		{Op: OpPong},
		{Op: OpErr, ErrText: "slow-consumer"},
		{Op: OpOK},
	}
	var stream bytes.Buffer
	for i := 0; i < frames; i++ {
		wire, err := Encode(patterns[i%len(patterns)])
		if err != nil {
			t.Fatalf("encode pattern %d: %v", i, err)
		}
		stream.Write(wire)
	}
	return stream.Bytes()
}

// frameSignature renders a decoded frame back to wire bytes so frame
// sequences produced under different chunking can be compared canonically.
func frameSignature(t testing.TB, frames []*Message) [][]byte {
	t.Helper()
	out := make([][]byte, 0, len(frames))
	for _, m := range frames {
		wire, err := Encode(m)
		if err != nil {
			t.Fatalf(">signature encode: %v", err)
		}
		out = append(out, wire)
	}
	return out
}

func sameSignature(a, b [][]byte) bool {
	if len(a) != len(b) {
		return false
	}
	for i := range a {
		if !bytes.Equal(a[i], b[i]) {
			return false
		}
	}
	return true
}
