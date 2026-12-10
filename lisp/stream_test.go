package lisp

import (
	"bytes"
	"errors"
	"io"
	"sync"
	"testing"
)

// buildMixedStream concatenates several valid frames followed by one bad
// frame, returning the raw bytes and the expected decode outcomes.
func buildMixedStream(t *testing.T) ([]byte, []MessageType, int64) {
	t.Helper()
	good := []Message{
		sampleMapRequest(2),
		sampleReply(),
		sampleRegister(),
		sampleNotify(true),
		sampleECM(sampleReply(), false),
		sampleECM(sampleReply(), true),
		sampleMapRequest(1),
	}
	var stream []byte
	types := make([]MessageType, 0, len(good)+1)
	for _, m := range good {
		w, err := Marshal(m)
		if err != nil {
			t.Fatal(err)
		}
		stream = append(stream, w...)
		types = append(types, m.messageType())
	}

	// A valid reply whose record count is inflated; it will be rejected.
	bad, _ := Marshal(sampleReply())
	bad[3] = 0x7f
	badOffset := int64(len(stream))
	stream = append(stream, bad...)
	return stream, types, badOffset
}

type outcome struct {
	types  []MessageType
	err    *FrameError
	offset int64
}

func feed(t *testing.T, stream []byte, split func(n int) []int) outcome {
	t.Helper()
	d := NewDecoder(nil)
	var got []MessageType
	for _, size := range split(len(stream)) {
		// sizes partition the stream
		_ = size
	}

	chunks := split(len(stream))
	pos := 0
	for _, size := range chunks {
		if _, err := d.Write(stream[pos : pos+size]); err != nil {
			// Memory-limit style errors are part of the expected outcome.
			fe, ok := err.(*FrameError)
			if !ok {
				t.Fatalf("unexpected write error type: %v", err)
			}
			return outcome{got, fe, fe.Offset}
		}
		pos += size
		for {
			m, err := d.Next()
			if err != nil {
				fe := err.(*FrameError)
				return outcome{got, fe, fe.Offset}
			}
			if m == nil {
				break
			}
			got = append(got, m.messageType())
		}
	}
	if err := d.Close(); err != nil {
		fe := err.(*FrameError)
		return outcome{got, fe, fe.Offset}
	}
	return outcome{got, nil, d.StreamOffset()}
}

func wholeChunks(n int) []int { return []int{n} }
func byteChunks(n int) []int  { return repeat(n, 1) }

func repeat(n, v int) []int {
	out := make([]int, n)
	for i := range out {
		out[i] = v
	}
	return out
}

// randomChunks produces a deterministic pseudo-random partition.
func randomChunks(seed int64) func(int) []int {
	return func(n int) []int {
		r := newRng(uint64(seed))
		var sizes []int
		remaining := n
		for remaining > 0 {
			s := 1 + r.intn(remaining)
			sizes = append(sizes, s)
			remaining -= s
		}
		return sizes
	}
}

func TestChunkingEquivalence(t *testing.T) {
	stream, wantTypes, badOffset := buildMixedStream(t)

	partitions := []func(int) []int{
		wholeChunks,
		byteChunks,
		randomChunks(1),
		randomChunks(2),
		randomChunks(42),
		randomChunks(9999),
	}
	var reference *outcome
	for i, split := range partitions {
		oc := feed(t, stream, split)
		if i == 0 {
			reference = &oc
		}
		if !equalTypes(reference.types, oc.types) {
			t.Fatalf("partition %d type sequence mismatch:\nwant=%v\ngot =%v", i, reference.types, oc.types)
		}
		if reference.err == nil || oc.err == nil {
			if reference.err != oc.err {
				t.Fatalf("partition %d error mismatch: %v vs %v", i, reference.err, oc.err)
			}
		} else if reference.err.Kind != oc.err.Kind {
			t.Fatalf("partition %d error kind mismatch: %v vs %v", i, reference.err, oc.err)
		}
		if reference.offset != oc.offset || oc.offset != badOffset {
			t.Fatalf("partition %d rejection offset mismatch: want %d got ref=%d oc=%d",
				i, badOffset, reference.offset, oc.offset)
		}
	}

	// The good frames preceding the bad one must all have surfaced.
	if !equalTypes(wantTypes, reference.types) {
		t.Fatalf("decoded type sequence mismatch:\nwant=%v\ngot =%v", wantTypes, reference.types)
	}
}

func equalTypes(a, b []MessageType) bool {
	if len(a) != len(b) {
		return false
	}
	for i := range a {
		if a[i] != b[i] {
			return false
		}
	}
	return true
}

func TestPartialFrameHeldUntilComplete(t *testing.T) {
	wire, _ := Marshal(sampleReply())
	d := NewDecoder(nil)
	var delivered Message
	for i := 0; i < len(wire); i++ {
		if _, err := d.Write(wire[i : i+1]); err != nil {
			t.Fatal(err)
		}
		m, err := d.Next()
		if err != nil {
			t.Fatalf("unexpected error at partial byte %d: %v", i, err)
		}
		if i < len(wire)-1 && m != nil {
			t.Fatalf("frame completed early at byte %d", i)
		}
		if m != nil {
			delivered = m
		}
	}
	if delivered == nil {
		t.Fatal("final frame not delivered")
	}
	if d.Buffered() != 0 || d.StreamOffset() != int64(len(wire)) {
		t.Fatal("decoder state not drained after final frame")
	}
	if err := d.Close(); err != nil {
		t.Fatalf("close after drain: %v", err)
	}
}

func TestCloseReportsTruncation(t *testing.T) {
	wire, _ := Marshal(sampleReply())
	d := NewDecoder(nil)
	_, _ = d.Write(wire[:len(wire)-3])
	err := d.Close()
	if err == nil || err.(*FrameError).Kind != KindTruncated {
		t.Fatalf("want KindTruncated, got %v", err)
	}
}

type errReader struct{ data []byte }

func (e *errReader) Read(p []byte) (int, error) {
	if len(e.data) == 0 {
		return 0, io.EOF
	}
	n := copy(p, e.data)
	e.data = e.data[n:]
	return n, nil
}

func TestDecodeStreamHelper(t *testing.T) {
	stream, wantTypes, _ := buildMixedStream(t)
	var got []MessageType
	err := DecodeStream(&errReader{data: stream}, nil, func(m Message) error {
		got = append(got, m.messageType())
		return nil
	})
	if err == nil {
		t.Fatal("expected rejection of the trailing bad frame")
	}
	if !equalTypes(wantTypes, got) {
		t.Fatalf("helper sequence mismatch: want=%v got=%v", wantTypes, got)
	}

	// A clean stream drains without error and reports EOF.
	clean := stream[:len(stream)-len(marshalOrDie(t, sampleReply()))]
	got = nil
	if err := DecodeStream(&errReader{data: clean}, nil, func(m Message) error {
		got = append(got, m.messageType())
		return nil
	}); err != nil {
		t.Fatalf("clean stream failed: %v", err)
	}
	if len(got) != len(wantTypes) {
		t.Fatalf("clean stream decoded %d frames, want %d", len(got), len(wantTypes))
	}
}

func marshalOrDie(t *testing.T, m Message) []byte {
	t.Helper()
	b, err := Marshal(m)
	if err != nil {
		t.Fatal(err)
	}
	return b
}

func TestConcurrentDecodersRace(t *testing.T) {
	stream, _, _ := buildMixedStream(t)
	const goroutines = 16
	var wg sync.WaitGroup
	wg.Add(goroutines)
	for g := 0; g < goroutines; g++ {
		g := g
		go func() {
			defer wg.Done()
			split := randomChunks(int64(g + 1))
			oc := feed(t, stream, split)
			if oc.err == nil {
				t.Errorf("goroutine %d expected a rejection", g)
			}
		}()
	}
	wg.Wait()
}

func TestHandlerErrorPropagates(t *testing.T) {
	wire, _ := Marshal(sampleReply())
	sentinel := errors.New("stop")
	err := DecodeStream(bytes.NewReader(wire), nil, func(Message) error { return sentinel })
	if !errors.Is(err, sentinel) {
		t.Fatalf("handler error not propagated: %v", err)
	}
}
