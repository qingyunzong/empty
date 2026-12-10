package natswire

import (
	"bytes"
	"errors"
	"testing"
)

func TestRoundTripAllOperations(t *testing.T) {
	headerBlock := []byte("NATS/1.0 200 OK\r\nFoo: bar\r\n\r\n")
	body := []byte("payload-bytes")
	hpubData := append(append([]byte(nil), headerBlock...), body...)

	messages := []*Message{
		{Op: OpConnect, JSON: []byte(`{"verbose":false,"user":"u"}`)},
		{Op: OpInfo, JSON: []byte(`{"server_id":"n1","max_payload":1048576}`)},
		{Op: OpPub, Subject: "foo.bar", Reply: "inbox.1", Data: []byte("hello")},
		{Op: OpPub, Subject: "foo", Reply: "_INBOX.x", Data: []byte{}},
		{Op: OpHPub, Subject: "foo.bar", Reply: "inbox.2", HeaderLen: len(headerBlock), Data: hpubData},
		{Op: OpSub, Subject: "foo.*", Reply: "workers", SID: "sid-1"},
		{Op: OpSub, Subject: "foo.>", Reply: "workers", SID: "sid-2"},
		{Op: OpUnsub, SID: "sid-1"},
		{Op: OpUnsub, SID: "sid-2", HasMax: true, MaxMsgs: 42},
		{Op: OpMsg, Subject: "foo.bar", Reply: "inbox.9", Data: []byte("delivered")},
		{Op: OpHMsg, Subject: "foo.bar", Reply: "inbox.9", HeaderLen: len(headerBlock), Data: hpubData},
		{Op: OpPing},
		{Op: OpPong},
		{Op: OpErr, ErrText: "Authorization Violation"},
		{Op: OpOK},
	}

	var stream []byte
	for _, m := range messages {
		wire, err := Encode(m)
		if err != nil {
			t.Fatalf("encode %s: %v", m.Op, err)
		}
		stream = append(stream, wire...)
	}

	frames, err := DecodeAll(stream, DefaultConfig())
	if err != nil {
		t.Fatalf("decode stream: %v", err)
	}
	if len(frames) != len(messages) {
		t.Fatalf("frame count: got %d, want %d", len(frames), len(messages))
	}
	for i, want := range messages {
		got := frames[i]
		if got.Op != want.Op {
			t.Fatalf("frame %d op: got %s, want %s", i, got.Op, want.Op)
		}
		rewire, rerr := Encode(got)
		if rerr != nil {
			t.Fatalf("re-encode frame %d: %v", i, rerr)
		}
		original, encErr := Encode(want)
		if encErr != nil {
			t.Fatalf("original encode: %v", encErr)
		}
		if !bytes.Equal(rewire, original) {
			t.Fatalf("frame %d round trip mismatch:\n got %q\nwant %q", i, rewire, original)
		}
	}

	hmsg := frames[10]
	if !bytes.Equal(hmsg.Header, headerBlock) || !bytes.Equal(hmsg.Body, body) {
		t.Fatalf("HMSG header/body split corrupted: hdr=%q body=%q", hmsg.Header, hmsg.Body)
	}
}

func TestPayloadMayContainCRLF(t *testing.T) {
	payload := []byte("line1\r\nline2\r\n")
	wire, err := Encode(&Message{Op: OpPub, Subject: "a", Reply: "b", Data: payload})
	if err != nil {
		t.Fatalf("encode: %v", err)
	}
	msg := decodeOne(t, wire)
	if !bytes.Equal(msg.Data, payload) {
		t.Fatalf("payload mismatch: got %q want %q", msg.Data, payload)
	}
}

func TestEncoderRejectsInvalidMessages(t *testing.T) {
	cases := []struct {
		name string
		msg  *Message
		want error
	}{
		{"unknown op", &Message{Op: OpUnknown}, ErrUnknownOperation},
		{"bad json", &Message{Op: OpConnect, JSON: []byte("{")}, ErrInvalidJSON},
		{"bad subject", &Message{Op: OpPub, Subject: "a..b", Reply: "r", Data: nil}, ErrBadSubject},
		{"wildcard", &Message{Op: OpPub, Subject: "a.*", Reply: "r"}, ErrBadSubject},
		{"header over total", &Message{Op: OpHPub, Subject: "a", Reply: "r",
			HeaderLen: 9, Data: []byte("short")}, ErrHeaderExceedsTotal},
		{"negative max", &Message{Op: OpUnsub, SID: "s", HasMax: true, MaxMsgs: -1}, ErrNegativeLength},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			if _, err := Encode(tc.msg); !errors.Is(err, tc.want) {
				t.Fatalf("got %v, want %v", err, tc.want)
			}
		})
	}
}
