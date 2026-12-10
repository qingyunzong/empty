package msrp

import (
	"bytes"
	"errors"
	"sync"
	"testing"
)

func TestDecoderAllSplitSizes(t *testing.T) {
	body := []byte("prefix\r\n-------forged-sentinel\r\nanother fake\r\nsuffix")
	frame := &Frame{
		TransactionID: "tx-1234",
		Method:        "SEND",
		Status:        -1,
		Headers: []Header{
			{Name: "Message-ID", Value: "message-1"},
			{Name: "Content-Type", Value: "text/plain"},
		},
		ByteRange: &ByteRange{Start: 1, End: len(body), Total: len(body)},
		Body:      body,
		EndFlag:   '$',
	}
	wire, err := MarshalFrame(frame)
	if err != nil {
		t.Fatalf("MarshalFrame: %v", err)
	}

	expected, err := NewDecoder(DefaultLimits()).Feed(wire)
	if err != nil {
		t.Fatalf("decode whole frame: %v", err)
	}
	if len(expected) != 1 || !bytes.Equal(expected[0].Body, body) || !expected[0].IsComplete() {
		t.Fatalf("unexpected whole-frame decode: %+v", expected)
	}

	for split := 1; split <= len(wire); split++ {
		decoder := NewDecoder(DefaultLimits())
		var got []*Frame
		for offset := 0; offset < len(wire); offset += split {
			end := offset + split
			if end > len(wire) {
				end = len(wire)
			}
			frames, err := decoder.Feed(wire[offset:end])
			if err != nil {
				t.Fatalf("split=%d offset=%d: %v", split, offset, err)
			}
			got = append(got, frames...)
		}
		if len(got) != 1 || !framesEqual(got[0], expected[0]) {
			t.Fatalf("split=%d produced %d frames", split, len(got))
		}
	}
}

func TestDecoderTwoFramesAcrossArbitraryBoundary(t *testing.T) {
	first := testFrame("tx1", "msg1", 1, 5, 10, false, []byte("12345"))
	second := testFrame("tx2", "msg2", 1, 3, 3, true, []byte("abc"))
	wire, err := MarshalFrame(first)
	if err != nil {
		t.Fatal(err)
	}
	secondWire, err := MarshalFrame(second)
	if err != nil {
		t.Fatal(err)
	}
	wire = append(wire, secondWire...)

	for boundary := 0; boundary <= len(wire); boundary++ {
		decoder := NewDecoder(DefaultLimits())
		framesA, err := decoder.Feed(wire[:boundary])
		if err != nil {
			t.Fatalf("boundary=%d first feed: %v", boundary, err)
		}
		framesB, err := decoder.Feed(wire[boundary:])
		if err != nil {
			t.Fatalf("boundary=%d second feed: %v", boundary, err)
		}
		got := append(framesA, framesB...)
		if len(got) != 2 || got[0].TransactionID != "tx1" || got[1].TransactionID != "tx2" {
			t.Fatalf("boundary=%d got %#v", boundary, got)
		}
	}
}

func TestResponseFrameRoundTrip(t *testing.T) {
	frame := &Frame{
		TransactionID: "response-tx",
		Status:        200,
		Reason:        "OK",
		Headers:       []Header{{Name: "To-Path", Value: "msrps://relay.example"}},
		EndFlag:       '$',
	}
	wire, err := MarshalFrame(frame)
	if err != nil {
		t.Fatal(err)
	}
	frames, err := NewDecoder(DefaultLimits()).Feed(wire)
	if err != nil {
		t.Fatal(err)
	}
	if len(frames) != 1 || frames[0].Status != 200 || frames[0].Reason != "OK" || !frames[0].IsComplete() {
		t.Fatalf("bad response frame: %#v", frames)
	}
}

func TestRejectInvalidRanges(t *testing.T) {
	tests := map[string]string{
		"wildcard start":      "*-5/10",
		"wildcard end":        "1-*/10",
		"wildcard total":      "1-5/*",
		"reversed":            "6-5/10",
		"end beyond total":    "1-11/10",
		"zero invalid":        "1-1/0",
		"zero start invalid":  "2-0/0",
		"empty total invalid": "1-0/1",
		"overflow":            "9999999999-9999999999/9999999999",
		"leading zero":        "01-05/10",
	}
	for name, value := range tests {
		t.Run(name, func(t *testing.T) {
			wire := testWireWithRange("tx", value, []byte("12345"))
			_, err := NewDecoder(DefaultLimits()).Feed(wire)
			if err == nil {
				t.Fatalf("expected rejection for %s", value)
			}
		})
	}
}

func TestRejectDuplicateMessageID(t *testing.T) {
	session := NewSession(DefaultLimits())
	first := testFrame("tx1", "same", 1, 3, 6, false, []byte("abc"))
	restart := testFrame("tx2", "same", 1, 3, 6, false, []byte("xyz"))
	wire, err := MarshalFrame(first)
	if err != nil {
		t.Fatal(err)
	}
	restartWire, err := MarshalFrame(restart)
	if err != nil {
		t.Fatal(err)
	}
	wire = append(wire, restartWire...)
	_, err = session.Feed(wire)
	if !errors.Is(err, ErrOverlappingByteRange) {
		t.Fatalf("expected duplicate rejection, got %v", err)
	}
}

func TestTransactionIDSplitAtEveryByte(t *testing.T) {
	frame := &Frame{
		TransactionID: "abcdefghijklmnop",
		Method:        "SEND",
		Status:        -1,
		Headers:       []Header{{Name: "Message-ID", Value: "m"}},
		ByteRange:     &ByteRange{Start: 1, End: 0, Total: 0},
		EndFlag:       '$',
	}
	wire, err := MarshalFrame(frame)
	if err != nil {
		t.Fatal(err)
	}
	for split := 1; split < len(wire); split++ {
		decoder := NewDecoder(DefaultLimits())
		first, err := decoder.Feed(wire[:split])
		if err != nil {
			t.Fatalf("split=%d first: %v", split, err)
		}
		second, err := decoder.Feed(wire[split:])
		if err != nil {
			t.Fatalf("split=%d second: %v", split, err)
		}
		frames := append(first, second...)
		if len(frames) != 1 || frames[0].TransactionID != frame.TransactionID {
			t.Fatalf("split=%d bad frame: %#v", split, frames)
		}
	}
}

func TestDefaultSessionAllowsNear16MiBMessage(t *testing.T) {
	limits := DefaultLimits()
	size := limits.MaxBodyBytes
	frame := testFrame("tx", "msg", 1, size, size, true, make([]byte, size))
	wire, err := MarshalFrame(frame)
	if err != nil {
		t.Fatal(err)
	}
	events, err := NewSession(DefaultLimits()).Feed(wire)
	if err != nil {
		t.Fatalf("allowed body rejected: %v", err)
	}
	if len(events) != 1 || events[0].Message == nil || len(events[0].Message.Body) != size {
		t.Fatalf("unexpected event: %#v", events)
	}
}

func TestRejectForgedEndSentinel(t *testing.T) {
	body := []byte("-------wrong\r\n")
	frame := testFrame("real-tx", "msg", 1, len(body), len(body), true, body)
	wire, err := MarshalFrame(frame)
	if err != nil {
		t.Fatal(err)
	}

	cut := bytes.Index(wire, []byte("-------real-tx$"))
	if cut < 0 {
		t.Fatal("end sentinel not found")
	}
	forged := append([]byte{}, wire[:cut]...)
	forged = append(forged, []byte("------real-tx$\r\nX")...)
	_, err = NewDecoder(DefaultLimits()).Feed(forged)
	if !errors.Is(err, ErrInvalidEndSentinel) {
		t.Fatalf("expected ErrInvalidEndSentinel, got %v", err)
	}
}

func TestSessionReassembly(t *testing.T) {
	session := NewSession(DefaultLimits())
	first := testFrame("tx1", "msg", 1, 5, 10, false, []byte("12345"))
	second := testFrame("tx2", "msg", 6, 10, 10, true, []byte("67890"))

	wire, err := MarshalFrame(first)
	if err != nil {
		t.Fatal(err)
	}
	secondWire, err := MarshalFrame(second)
	if err != nil {
		t.Fatal(err)
	}
	wire = append(wire, secondWire...)

	events, err := session.Feed(wire)
	if err != nil {
		t.Fatal(err)
	}
	if len(events) != 2 || events[1].Message == nil {
		t.Fatalf("unexpected events: %#v", events)
	}
	if string(events[1].Message.Body) != "1234567890" {
		t.Fatalf("reassembled body: %q", events[1].Message.Body)
	}
}

func TestSessionReassemblyOneByteAtATime(t *testing.T) {
	session := NewSession(DefaultLimits())
	first := testFrame("tx1", "msg", 1, 5, 10, false, []byte("12345"))
	second := testFrame("tx2", "msg", 6, 10, 10, true, []byte("67890"))
	wire, err := MarshalFrame(first)
	if err != nil {
		t.Fatal(err)
	}
	secondWire, err := MarshalFrame(second)
	if err != nil {
		t.Fatal(err)
	}
	wire = append(wire, secondWire...)

	var events []Event
	for index := 0; index < len(wire); index++ {
		part, err := session.Feed(wire[index : index+1])
		if err != nil {
			t.Fatalf("byte %d: %v", index, err)
		}
		events = append(events, part...)
	}
	if len(events) != 2 || events[1].Message == nil || string(events[1].Message.Body) != "1234567890" {
		t.Fatalf("unexpected one-byte reassembly: %#v", events)
	}
}

func TestSessionRejectOverlapAndGap(t *testing.T) {
	tests := [][2]*Frame{
		{
			testFrame("a", "m", 1, 5, 10, false, []byte("12345")),
			testFrame("b", "m", 5, 10, 10, true, []byte("567890")),
		},
		{
			testFrame("a", "m", 1, 5, 10, false, []byte("12345")),
			testFrame("b", "m", 7, 10, 10, true, []byte("7890")),
		},
		{
			testFrame("a", "m", 1, 5, 10, false, []byte("12345")),
			testFrame("b", "m", 1, 5, 10, false, []byte("12345")),
		},
	}
	for index, pair := range tests {
		session := NewSession(DefaultLimits())
		wire, err := MarshalFrame(pair[0])
		if err != nil {
			t.Fatal(err)
		}
		next, err := MarshalFrame(pair[1])
		if err != nil {
			t.Fatal(err)
		}
		wire = append(wire, next...)
		_, err = session.Feed(wire)
		if !errors.Is(err, ErrOverlappingByteRange) {
			t.Fatalf("case %d: expected overlap, got %v", index, err)
		}
	}
}

func TestSessionErrorReleasesBufferedMessage(t *testing.T) {
	session := NewSession(DefaultLimits())
	first := testFrame("a", "m", 1, 5, 10, false, []byte("12345"))
	bad := testFrame("b", "m", 7, 10, 10, true, []byte("7890"))
	wire, err := MarshalFrame(first)
	if err != nil {
		t.Fatal(err)
	}
	badWire, err := MarshalFrame(bad)
	if err != nil {
		t.Fatal(err)
	}
	wire = append(wire, badWire...)
	if _, err := session.Feed(wire); !errors.Is(err, ErrOverlappingByteRange) {
		t.Fatalf("expected overlap, got %v", err)
	}
	if session.memory != 0 || len(session.states) != 0 {
		t.Fatalf("buffered state not released: memory=%d states=%d", session.memory, len(session.states))
	}
}

func TestSessionRejectsContinuationFlagMismatch(t *testing.T) {
	tests := []struct {
		name  string
		frame *Frame
	}{
		{
			name:  "non-final marked complete",
			frame: testFrame("a", "m", 1, 5, 10, true, []byte("12345")),
		},
		{
			name: "final marked continuation",
			frame: &Frame{
				TransactionID: "a",
				Method:        "SEND",
				Status:        -1,
				Headers:       []Header{{Name: "Message-ID", Value: "m"}},
				ByteRange:     &ByteRange{Start: 1, End: 5, Total: 5},
				Body:          []byte("12345"),
				EndFlag:       '+',
			},
		},
	}
	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			wire, err := MarshalFrame(test.frame)
			if err != nil {
				t.Fatal(err)
			}
			if _, err := NewSession(DefaultLimits()).Feed(wire); !errors.Is(err, ErrInconsistentContinuation) {
				t.Fatalf("expected continuation error, got %v", err)
			}
		})
	}
}

func TestAbortReleasesMessage(t *testing.T) {
	session := NewSession(DefaultLimits())
	first := testFrame("tx1", "msg", 1, 5, 10, false, []byte("12345"))
	firstWire, err := MarshalFrame(first)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := session.Feed(firstWire); err != nil {
		t.Fatal(err)
	}

	abort := &Frame{
		TransactionID: "tx2",
		Method:        "SEND",
		Status:        -1,
		Headers:       []Header{{Name: "Message-ID", Value: "msg"}},
		ByteRange:     &ByteRange{Start: 1, End: 0, Total: 0},
		EndFlag:       '#',
	}
	abortWire, err := MarshalFrame(abort)
	if err != nil {
		t.Fatal(err)
	}
	events, err := session.Feed(abortWire)
	if err != nil {
		t.Fatal(err)
	}
	if len(events) != 1 || !events[0].Aborted || session.memory != 0 {
		t.Fatalf("unexpected abort result: %#v memory=%d", events, session.memory)
	}
}

func TestChunkWriterRoundTrip(t *testing.T) {
	var buffer bytes.Buffer
	writer, err := NewChunkWriter(&buffer, "tx", "msg", 10, 4, []Header{{Name: "Content-Type", Value: "text/plain"}})
	if err != nil {
		t.Fatal(err)
	}
	if _, err := writer.Write([]byte("1234567890")); err != nil {
		t.Fatal(err)
	}
	if err := writer.Close(); err != nil {
		t.Fatal(err)
	}

	session := NewSession(DefaultLimits())
	events, err := session.Feed(buffer.Bytes())
	if err != nil {
		t.Fatal(err)
	}
	last := events[len(events)-1]
	if last.Message == nil || string(last.Message.Body) != "1234567890" {
		t.Fatalf("bad round trip: %#v", events)
	}
}

func TestChunkWriterAbortOnIncompleteClose(t *testing.T) {
	var buffer bytes.Buffer
	writer, err := NewChunkWriter(&buffer, "tx", "msg", 10, 4, nil)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := writer.Write([]byte("1234")); err != nil {
		t.Fatal(err)
	}
	if err := writer.Close(); err != nil {
		t.Fatal(err)
	}
	events, err := NewSession(DefaultLimits()).Feed(buffer.Bytes())
	if err != nil {
		t.Fatal(err)
	}
	if len(events) != 2 || !events[1].Aborted {
		t.Fatalf("expected chunk then abort, got %#v", events)
	}
}

func TestMemoryLimit(t *testing.T) {
	limits := DefaultLimits()
	limits.MaxSessionBytes = 1024
	limits.MaxBodyBytes = 1024
	limits.MaxBufferBytes = 2048
	frame := testFrame("tx", "msg", 1, 1025, 1025, true, make([]byte, 1025))
	wire, err := MarshalFrame(frame)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := NewSession(limits).Feed(wire); !errors.Is(err, ErrBodyTooLarge) && !errors.Is(err, ErrSessionMemoryLimit) {
		t.Fatalf("expected memory error, got %v", err)
	}
}

func TestConcurrentDecodersHaveNoRace(t *testing.T) {
	wire, err := MarshalFrame(testFrame("tx", "msg", 1, 8, 8, true, []byte("12345678")))
	if err != nil {
		t.Fatal(err)
	}
	var wait sync.WaitGroup
	for worker := 0; worker < 32; worker++ {
		wait.Add(1)
		go func() {
			defer wait.Done()
			decoder := NewDecoder(DefaultLimits())
			if _, err := decoder.Feed(wire); err != nil {
				t.Errorf("decode: %v", err)
			}
		}()
	}
	wait.Wait()
}

func TestDecoderAndSessionResetAfterError(t *testing.T) {
	decoder := NewDecoder(DefaultLimits())
	if _, err := decoder.Feed([]byte("MSRP tx\r\n\r\n")); err == nil {
		t.Fatal("expected parser error")
	}
	decoder.Reset()
	wire, err := MarshalFrame(testFrame("tx", "m", 1, 1, 1, true, []byte("x")))
	if err != nil {
		t.Fatal(err)
	}
	frames, err := decoder.Feed(wire)
	if err != nil || len(frames) != 1 {
		t.Fatalf("decoder reset failed: frames=%#v err=%v", frames, err)
	}

	session := NewSession(DefaultLimits())
	if _, err := session.Feed(testWireWithRange("tx", "6-5/10", []byte("12345"))); err == nil {
		t.Fatal("expected session parser error")
	}
	session.Reset()
	events, err := session.Feed(wire)
	if err != nil || len(events) != 1 || events[0].Message == nil {
		t.Fatalf("session reset failed: events=%#v err=%v", events, err)
	}
}

func BenchmarkDecoder(b *testing.B) {
	frame := testFrame("tx", "msg", 1, 64, 64, true, bytes.Repeat([]byte("x"), 64))
	wire, err := MarshalFrame(frame)
	if err != nil {
		b.Fatal(err)
	}
	b.SetBytes(int64(len(wire)))
	b.ReportAllocs()
	b.ResetTimer()
	for index := 0; index < b.N; index++ {
		decoder := NewDecoder(DefaultLimits())
		if _, err := decoder.Feed(wire); err != nil {
			b.Fatal(err)
		}
	}
}

func BenchmarkDecoderReused(b *testing.B) {
	frame := testFrame("tx", "msg", 1, 64, 64, true, bytes.Repeat([]byte("x"), 64))
	wire, err := MarshalFrame(frame)
	if err != nil {
		b.Fatal(err)
	}
	b.SetBytes(int64(len(wire)))
	b.ReportAllocs()
	b.ResetTimer()
	decoder := NewDecoder(DefaultLimits())
	for index := 0; index < b.N; index++ {
		decoder.Reset()
		if _, err := decoder.Feed(wire); err != nil {
			b.Fatal(err)
		}
	}
}

func testFrame(transaction, message string, start, end, total int, final bool, body []byte) *Frame {
	flag := byte('+')
	if final {
		flag = '$'
	}
	return &Frame{
		TransactionID: transaction,
		Method:        "SEND",
		Status:        -1,
		Headers:       []Header{{Name: "Message-ID", Value: message}},
		ByteRange:     &ByteRange{Start: start, End: end, Total: total},
		Body:          body,
		EndFlag:       flag,
	}
}

func testWireWithRange(transaction, value string, body []byte) []byte {
	var buffer bytes.Buffer
	buffer.WriteString("MSRP " + transaction + " SEND\r\n")
	buffer.WriteString("Message-ID: msg\r\n")
	buffer.WriteString("Byte-Range: " + value + "\r\n\r\n")
	buffer.Write(body)
	buffer.WriteString(hyphens + transaction + "$\r\n")
	return buffer.Bytes()
}

func framesEqual(left, right *Frame) bool {
	if left.TransactionID != right.TransactionID ||
		left.Method != right.Method ||
		left.Status != right.Status ||
		left.EndFlag != right.EndFlag ||
		!bytes.Equal(left.Body, right.Body) ||
		len(left.Headers) != len(right.Headers) {
		return false
	}
	for index := range left.Headers {
		if left.Headers[index] != right.Headers[index] {
			return false
		}
	}
	if (left.ByteRange == nil) != (right.ByteRange == nil) {
		return false
	}
	return left.ByteRange == nil || *left.ByteRange == *right.ByteRange
}
