package natswire

import "testing"

func TestMessageLifetimeAndClone(t *testing.T) {
	dec := mustDecoder(t, DefaultConfig())

	var aliased *Message
	var cloned *Message
	first := []byte("PUB a b 5\r\nhello\r\n")
	if err := dec.Feed(first, func(m *Message) {
		aliased = m
		cloned = m.Clone()
	}); err != nil {
		t.Fatalf("first feed: %v", err)
	}
	if string(aliased.Data) != "hello" || string(cloned.Data) != "hello" {
		t.Fatal("payload not captured")
	}

	// A subsequent Feed reuses the decoder buffer; the cloned copy must
	// remain intact regardless of what happens to the aliased slice.
	second := []byte("PUB a b 3\r\nxyz\r\n")
	if err := dec.Feed(second, func(*Message) {}); err != nil {
		t.Fatalf("second feed: %v", err)
	}
	if string(cloned.Data) != "hello" {
		t.Fatalf("clone corrupted: %q", cloned.Data)
	}
	if cloned.Subject != "a" || cloned.Reply != "b" {
		t.Fatalf("clone string fields lost: %+v", cloned)
	}
}

func TestOffsetAdvancesAcrossFrames(t *testing.T) {
	dec := mustDecoder(t, DefaultConfig())
	stream := []byte("PING\r\nPONG\r\nPING\r\n")
	var seen []Op
	if err := dec.Feed(stream, func(m *Message) { seen = append(seen, m.Op) }); err != nil {
		t.Fatalf("feed: %v", err)
	}
	if len(seen) != 3 || dec.Offset() != int64(len(stream)) {
		t.Fatalf("seen=%v offset=%d want=%d", seen, dec.Offset(), len(stream))
	}
	if dec.Buffered() != 0 {
		t.Fatalf("buffered=%d, want 0", dec.Buffered())
	}
}
