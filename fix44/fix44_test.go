package fix44_test

import (
	"bytes"
	"errors"
	"fmt"
	"io"
	"math/rand"
	"strconv"
	"sync"
	"sync/atomic"
	"testing"

	"prescreen.local/ps-e60d364dfe/fix44"
)

func sampleMessage(seed int) *fix44.Message {
	binary := make([]byte, 48+seed%29)
	for i := range binary {
		binary[i] = byte((i*37 + seed*13 + i*i) & 0xff)
	}
	// The binary payload deliberately contains the FIX delimiter and a fake
	// checksum tag. Length-driven 95/96 parsing must treat them as data.
	binary[7] = fix44.SOH
	binary[8] = '1'
	binary[9] = '0'
	binary[10] = '='
	binary[len(binary)-1] = fix44.SOH

	return fix44.NewMessage("D").
		AddString(49, "SENDER").
		AddString(56, "TARGET").
		AddString(34, strconv.Itoa(seed+1)).
		AddString(52, "20261209-08:00:00").
		AddString(11, fmt.Sprintf("ORDER-%06d", seed)).
		AddString(55, "AAPL").
		AddString(54, "1").
		AddString(38, "100").
		AddString(40, "2").
		AddString(44, "150.25").
		AddString(59, "0").
		AddRawData(binary)
}

func mustEncode(t *testing.T, message *fix44.Message, opts ...fix44.Option) []byte {
	t.Helper()
	frame, err := fix44.Encode(message, opts...)
	if err != nil {
		t.Fatalf("Encode() error = %v", err)
	}
	return frame
}

func mustDecode(t *testing.T, frame []byte, opts ...fix44.Option) *fix44.Message {
	t.Helper()
	message, err := fix44.Decode(frame, opts...)
	if err != nil {
		t.Fatalf("Decode() error = %v", err)
	}
	return message
}

func assertSameFields(t *testing.T, got, want *fix44.Message) {
	t.Helper()
	if got.BeginString != want.BeginString {
		t.Fatalf("BeginString = %q, want %q", got.BeginString, want.BeginString)
	}
	if len(got.Fields) != len(want.Fields) {
		t.Fatalf("field count = %d, want %d", len(got.Fields), len(want.Fields))
	}
	for i := range want.Fields {
		if got.Fields[i].Tag != want.Fields[i].Tag {
			t.Fatalf("field %d tag = %d, want %d", i, got.Fields[i].Tag, want.Fields[i].Tag)
		}
		if !bytes.Equal(got.Fields[i].Value, want.Fields[i].Value) {
			t.Fatalf("field %d tag %d value = %q, want %q", i, got.Fields[i].Tag, got.Fields[i].Value, want.Fields[i].Value)
		}
	}
}

func drainDecoder(t *testing.T, decoder *fix44.StreamDecoder) ([]*fix44.Message, []error) {
	t.Helper()
	var messages []*fix44.Message
	var protocolErrors []error
	for {
		message, err := decoder.Next()
		if err == nil {
			messages = append(messages, message)
			continue
		}
		if errors.Is(err, fix44.ErrNeedMore) || errors.Is(err, io.EOF) {
			return messages, protocolErrors
		}
		protocolErrors = append(protocolErrors, err)
	}
}

func chunkPlan(length int, strategy string, seed int) []int {
	var sizes []int
	remaining := length
	appendSize := func(size int) {
		if size > remaining {
			size = remaining
		}
		if size > 0 {
			sizes = append(sizes, size)
			remaining -= size
		}
	}

	switch strategy {
	case "all":
		return []int{length}
	case "byte":
		for remaining > 0 {
			appendSize(1)
		}
	case "fixed7":
		for remaining > 0 {
			appendSize(7)
		}
	case "random-small":
		rng := rand.New(rand.NewSource(int64(seed)))
		for remaining > 0 {
			appendSize(1 + rng.Intn(5))
		}
	case "random-128":
		rng := rand.New(rand.NewSource(int64(seed)))
		for remaining > 0 {
			appendSize(1 + rng.Intn(128))
		}
	default:
		panic("unknown chunk strategy " + strategy)
	}
	return sizes
}

func feedPlan(t *testing.T, data []byte, sizes []int, opts ...fix44.Option) []*fix44.Message {
	t.Helper()
	decoder := fix44.NewStreamDecoder(opts...)
	position := 0
	for _, size := range sizes {
		if position >= len(data) {
			break
		}
		end := position + size
		if end > len(data) {
			end = len(data)
		}
		if _, err := decoder.Write(data[position:end]); err != nil {
			t.Fatalf("Write() error = %v", err)
		}
		position = end
	}
	if position != len(data) {
		t.Fatalf("chunk plan consumed %d of %d bytes", position, len(data))
	}
	if err := decoder.Close(); err != nil {
		t.Fatalf("Close() error = %v", err)
	}
	messages, errs := drainDecoder(t, decoder)
	if len(errs) != 0 {
		t.Fatalf("unexpected decoder errors: %v", errs)
	}
	return messages
}

func buildSampleStream(t *testing.T, count int) ([]byte, []*fix44.Message) {
	t.Helper()
	var stream []byte
	wants := make([]*fix44.Message, count)
	for i := 0; i < count; i++ {
		message := sampleMessage(i)
		wants[i] = message
		stream = append(stream, mustEncode(t, message)...)
	}
	return stream, wants
}

func TestEncodeDecodeFIX44RoundTripWithBinarySOH(t *testing.T) {
	edgeCases := []struct {
		name string
		data []byte
	}{
		{name: "text-like", data: []byte("ORDER-DATA-0123456789")},
		{name: "empty", data: nil},
		{name: "only-soh", data: []byte{fix44.SOH, fix44.SOH, fix44.SOH}},
		{name: "soh-and-marker", data: []byte{
			0x00, 0x01, 0x02, fix44.SOH, '8', '=', 'F', 'I', 'X', '.', '4', '.', '4',
			fix44.SOH, '9', '=', '1', '0', fix44.SOH, '1', '0', '=', '2', '5', '5', fix44.SOH,
		}},
		{name: "trailing-soh", data: []byte{0x80, 0xff, 0x00, fix44.SOH}},
	}

	for _, tc := range edgeCases {
		t.Run(tc.name, func(t *testing.T) {
			want := fix44.NewMessage("D").
				AddString(49, "SENDER").
				AddString(11, "EDGE-ORDER").
				AddRawData(tc.data)
			frame := mustEncode(t, want)
			got := mustDecode(t, frame)
			assertSameFields(t, got, want)
			if !bytes.Equal(got.Raw, frame) {
				t.Fatalf("decoded Raw does not equal encoded frame")
			}
			expectedChecksum := int(fix44.Checksum(frame[:len(frame)-7]))
			if got.Checksum != expectedChecksum {
				t.Fatalf("Checksum = %d, want %d", got.Checksum, expectedChecksum)
			}
		})
	}
}

func TestChecksumAndCanonicalFrameLayout(t *testing.T) {
	frame := mustEncode(t, fix44.NewMessage("D").AddString(11, "X"))
	const expectedLength = 32
	if len(frame) != expectedLength {
		t.Fatalf("frame length = %d, want %d: %q", len(frame), expectedLength, frame)
	}
	if !bytes.HasPrefix(frame, []byte(fix44.BeginPrefix+"9=10\x0135=D\x0111=X\x01")) {
		t.Fatalf("unexpected canonical prefix/layout: %q", frame)
	}
	wantGolden := []byte("8=FIX.4.4\x019=10\x0135=D\x0111=X\x0110=219\x01")
	if !bytes.Equal(frame, wantGolden) {
		t.Fatalf("golden frame = %q, want %q", frame, wantGolden)
	}
	if frame[len(frame)-1] != fix44.SOH {
		t.Fatalf("frame must end with SOH")
	}
	digits := frame[len(frame)-4 : len(frame)-1]
	if !allASCIIDigits(digits) {
		t.Fatalf("checksum digits %q are not numeric", digits)
	}
	declared, err := strconv.Atoi(string(digits))
	if err != nil {
		t.Fatal(err)
	}
	if actual := int(fix44.Checksum(frame[:len(frame)-7])); declared != actual {
		t.Fatalf("declared checksum %d != computed %d", declared, actual)
	}
}

func allASCIIDigits(data []byte) bool {
	for _, value := range data {
		if value < '0' || value > '9' {
			return false
		}
	}
	return len(data) > 0
}

func TestArbitraryByteSplitsAreEquivalent(t *testing.T) {
	stream, wants := buildSampleStream(t, 24)
	strategies := []string{"all", "byte", "fixed7", "random-small", "random-128"}
	for _, strategy := range strategies {
		t.Run(strategy, func(t *testing.T) {
			sizes := chunkPlan(len(stream), strategy, 20261209)
			got := feedPlan(t, stream, sizes)
			if len(got) != len(wants) {
				t.Fatalf("message count = %d, want %d", len(got), len(wants))
			}
			for i := range wants {
				assertSameFields(t, got[i], wants[i])
			}
		})
	}
}

func TestEveryTwoByteCutIsEquivalent(t *testing.T) {
	frame := mustEncode(t, sampleMessage(99))
	want := sampleMessage(99)
	for cut := 0; cut <= len(frame); cut++ {
		decoder := fix44.NewStreamDecoder()
		if err := decoder.Feed(frame[:cut]); err != nil {
			t.Fatalf("cut %d first feed: %v", cut, err)
		}
		if err := decoder.Feed(frame[cut:]); err != nil {
			t.Fatalf("cut %d second feed: %v", cut, err)
		}
		if err := decoder.Close(); err != nil {
			t.Fatal(err)
		}
		messages, errs := drainDecoder(t, decoder)
		if len(errs) != 0 {
			t.Fatalf("cut %d errors = %v", cut, errs)
		}
		if len(messages) != 1 {
			t.Fatalf("cut %d message count = %d", cut, len(messages))
		}
		assertSameFields(t, messages[0], want)
	}
}

func TestNextDuringIncrementalFeed(t *testing.T) {
	stream, wants := buildSampleStream(t, 12)
	decoder := fix44.NewStreamDecoder()
	rng := rand.New(rand.NewSource(42))
	position := 0
	var got []*fix44.Message
	for position < len(stream) {
		size := 1 + rng.Intn(37)
		end := position + size
		if end > len(stream) {
			end = len(stream)
		}
		if err := decoder.Feed(stream[position:end]); err != nil {
			t.Fatal(err)
		}
		position = end
		for {
			message, err := decoder.Next()
			if errors.Is(err, fix44.ErrNeedMore) {
				break
			}
			if err != nil {
				t.Fatalf("unexpected Next error: %v", err)
			}
			got = append(got, message)
		}
	}
	if err := decoder.Close(); err != nil {
		t.Fatal(err)
	}
	remaining, errs := drainDecoder(t, decoder)
	if len(errs) != 0 {
		t.Fatalf("unexpected final errors: %v", errs)
	}
	got = append(got, remaining...)
	if len(got) != len(wants) {
		t.Fatalf("count = %d, want %d", len(got), len(wants))
	}
	for i := range wants {
		assertSameFields(t, got[i], wants[i])
	}
}

func TestStreamDecoderRepeatedSingleFrameReuse(t *testing.T) {
	decoder := fix44.NewStreamDecoder()
	for i := 0; i < 1000; i++ {
		want := sampleMessage(i % 64)
		frame := mustEncode(t, want)
		if err := decoder.Feed(frame); err != nil {
			t.Fatalf("iteration %d Feed: %v", i, err)
		}
		got, err := decoder.Next()
		if err != nil {
			t.Fatalf("iteration %d Next: %v", i, err)
		}
		assertSameFields(t, got, want)
	}
	if buffered := decoder.Buffered(); buffered != 0 {
		t.Fatalf("Buffered = %d after repeated single-frame drains, want 0", buffered)
	}
	stats := decoder.Stats()
	if stats.Messages != 1000 || stats.ProtocolErrors != 0 {
		t.Fatalf("unexpected stats: %+v", stats)
	}
}

func TestMissingBeginStringStrictAndLenient(t *testing.T) {
	missingBody := []byte("35=D\x0111=MISSING-BEGIN\x01")
	withoutBegin := buildTag9FrameWithBody(t, missingBody)

	_, err := fix44.Decode(withoutBegin)
	var protocolErr *fix44.ProtocolError
	if !errors.As(err, &protocolErr) || protocolErr.Code != fix44.CodeMissingBeginString {
		t.Fatalf("strict Decode error = %v, want CodeMissingBeginString", err)
	}

	message := mustDecode(t, withoutBegin, fix44.WithAllowMissingBeginString())
	if message.BeginString != "" {
		t.Fatalf("BeginString = %q, want empty", message.BeginString)
	}
	if msgType, ok := message.MsgType(); !ok || msgType != "D" {
		t.Fatalf("MsgType = %q ok=%v, want D", msgType, ok)
	}
	if value, _ := message.GetString(11); value != "MISSING-BEGIN" {
		t.Fatalf("tag 11 = %q", value)
	}

	lenient := fix44.NewStreamDecoder(fix44.WithAllowMissingBeginString())
	if err := lenient.Feed(withoutBegin); err != nil {
		t.Fatal(err)
	}
	if err := lenient.Close(); err != nil {
		t.Fatal(err)
	}
	messages, errs := drainDecoder(t, lenient)
	if len(errs) != 0 || len(messages) != 1 {
		t.Fatalf("lenient stream = %d messages, %v errors", len(messages), errs)
	}

	strict := fix44.NewStreamDecoder()
	if err := strict.Feed(withoutBegin); err != nil {
		t.Fatal(err)
	}
	if err := strict.Close(); err != nil {
		t.Fatal(err)
	}
	messages, errs = drainDecoder(t, strict)
	if len(messages) != 0 || len(errs) != 1 {
		t.Fatalf("strict stream = %d messages, %d errors", len(messages), len(errs))
	}
	if !errors.As(errs[0], &protocolErr) || protocolErr.Code != fix44.CodeMissingBeginString {
		t.Fatalf("strict stream error = %v, want missing-begin code", errs[0])
	}
}

func TestTag9LengthContradictionResynchronizes(t *testing.T) {
	bad := mustEncode(t, fix44.NewMessage("D").AddString(11, "X"))
	bodyLength := 10
	badLengthFrame := mutateTag9Length(t, bad, bodyLength+1)
	next := mustEncode(t, fix44.NewMessage("A").AddString(11, "NEXT"))
	stream := append(append([]byte(nil), badLengthFrame...), next...)

	_, directErr := fix44.Decode(badLengthFrame)
	var directProtocolErr *fix44.ProtocolError
	if !errors.As(directErr, &directProtocolErr) || directProtocolErr.Code != fix44.CodeLengthMismatch {
		t.Fatalf("direct Decode bad length error = %v, want CodeLengthMismatch", directErr)
	}

	decoder := fix44.NewStreamDecoder()
	if err := decoder.Feed(stream); err != nil {
		t.Fatal(err)
	}
	if err := decoder.Close(); err != nil {
		t.Fatal(err)
	}
	messages, errs := drainDecoder(t, decoder)
	if len(errs) != 1 {
		t.Fatalf("error count = %d, want 1: %v", len(errs), errs)
	}
	var protocolErr *fix44.ProtocolError
	if !errors.As(errs[0], &protocolErr) || protocolErr.Code != fix44.CodeChecksumPosition {
		t.Fatalf("error = %v, want CodeChecksumPosition", errs[0])
	}
	if len(messages) != 1 {
		t.Fatalf("recovered message count = %d, want 1", len(messages))
	}
	if msgType, _ := messages[0].MsgType(); msgType != "A" {
		t.Fatalf("recovered MsgType = %q, want A", msgType)
	}
	if value, _ := messages[0].GetString(11); value != "NEXT" {
		t.Fatalf("recovered tag 11 = %q", value)
	}
}

func TestChecksumMismatchConsumesExactFrame(t *testing.T) {
	bad := mustEncode(t, fix44.NewMessage("D").AddString(11, "CHECKSUM"))
	checksumStart := len(bad) - 7
	correct := int(fix44.Checksum(bad[:checksumStart]))
	replacement := fmt.Sprintf("%03d", (correct+1)%256)
	copy(bad[checksumStart+3:checksumStart+6], replacement)

	next := mustEncode(t, fix44.NewMessage("A").AddString(11, "AFTER-BAD-CRC"))
	stream := append(append([]byte(nil), bad...), next...)

	decoder := fix44.NewStreamDecoder()
	if err := decoder.Feed(stream); err != nil {
		t.Fatal(err)
	}
	if err := decoder.Close(); err != nil {
		t.Fatal(err)
	}
	messages, errs := drainDecoder(t, decoder)
	if len(errs) != 1 {
		t.Fatalf("error count = %d, want 1: %v", len(errs), errs)
	}
	var protocolErr *fix44.ProtocolError
	if !errors.As(errs[0], &protocolErr) || protocolErr.Code != fix44.CodeChecksumMismatch {
		t.Fatalf("error = %v, want CodeChecksumMismatch", errs[0])
	}
	if len(messages) != 1 {
		t.Fatalf("message count = %d, want 1", len(messages))
	}
	if value, _ := messages[0].GetString(11); value != "AFTER-BAD-CRC" {
		t.Fatalf("tag 11 = %q", value)
	}
	if stats := decoder.Stats(); stats.ProtocolErrors != 1 || stats.Messages != 1 {
		t.Fatalf("unexpected stats: %+v", stats)
	}
}

func TestBinaryLengthPairValidation(t *testing.T) {
	mismatchedBody := []byte("35=D\x0195=3\x0196=AB\x01")
	frame := buildFrameWithBody(t, mismatchedBody)
	_, err := fix44.Decode(frame)
	var protocolErr *fix44.ProtocolError
	if !errors.As(err, &protocolErr) || protocolErr.Code != fix44.CodeBinaryLength {
		t.Fatalf("binary mismatch error = %v, want CodeBinaryLength", err)
	}

	shortDataBody := []byte("35=D\x0195=1\x0196=AB\x01")
	_, err = fix44.Decode(buildFrameWithBody(t, shortDataBody))
	if !errors.As(err, &protocolErr) || protocolErr.Code != fix44.CodeBinaryLength {
		t.Fatalf("short binary error = %v, want CodeBinaryLength", err)
	}

	validBinaryBody := []byte("35=D\x0195=5\x0196=A\x01B\x01C\x01")
	// Tag 96 value is A SOH B SOH C (five bytes), followed by the field SOH.
	message := mustDecode(t, buildFrameWithBody(t, validBinaryBody))
	value, ok := message.Get(96)
	if !ok || !bytes.Equal(value, []byte{'A', fix44.SOH, 'B', fix44.SOH, 'C'}) {
		t.Fatalf("tag 96 value = %q ok=%v", value, ok)
	}
}

func TestTruncatedTailDoesNotPanic(t *testing.T) {
	frame := mustEncode(t, sampleMessage(7))
	for cut := 1; cut < len(frame); cut += 17 {
		decoder := fix44.NewStreamDecoder()
		if err := decoder.Feed(frame[:cut]); err != nil {
			t.Fatal(err)
		}
		if err := decoder.Close(); err != nil {
			t.Fatal(err)
		}
		_, err := decoder.Next()
		if err == nil || errors.Is(err, fix44.ErrNeedMore) || errors.Is(err, io.EOF) {
			t.Fatalf("cut %d: expected terminal protocol error, got %v", cut, err)
		}
	}
}

func TestConcurrentIndependentStreams(t *testing.T) {
	stream, wants := buildSampleStream(t, 40)
	const goroutines = 12
	var wg sync.WaitGroup
	for goroutine := 0; goroutine < goroutines; goroutine++ {
		wg.Add(1)
		go func(id int) {
			defer wg.Done()
			decoder := fix44.NewStreamDecoder()
			rng := rand.New(rand.NewSource(int64(id + 1)))
			position := 0
			for position < len(stream) {
				size := 1 + rng.Intn(97)
				end := position + size
				if end > len(stream) {
					end = len(stream)
				}
				if err := decoder.Feed(stream[position:end]); err != nil {
					t.Errorf("goroutine %d feed: %v", id, err)
					return
				}
				position = end
			}
			if err := decoder.Close(); err != nil {
				t.Errorf("goroutine %d close: %v", id, err)
				return
			}
			messages, errs := drainDecoder(t, decoder)
			if len(errs) != 0 || len(messages) != len(wants) {
				t.Errorf("goroutine %d: %d messages, %v errors", id, len(messages), errs)
				return
			}
			for i := range wants {
				assertSameFields(t, messages[i], wants[i])
			}
		}(goroutine)
	}
	wg.Wait()
}

func TestStreamDecoderConcurrentNext(t *testing.T) {
	_, wants := buildSampleStream(t, 500)
	var stream []byte
	for _, message := range wants {
		stream = append(stream, mustEncode(t, message)...)
	}
	decoder := fix44.NewStreamDecoder()
	if err := decoder.Feed(stream); err != nil {
		t.Fatal(err)
	}

	const workers = 8
	var total atomic.Int64
	var wg sync.WaitGroup
	for worker := 0; worker < workers; worker++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			var local int64
			for {
				message, err := decoder.Next()
				if errors.Is(err, fix44.ErrNeedMore) {
					break
				}
				if err != nil {
					t.Errorf("concurrent Next error: %v", err)
					return
				}
				if message == nil {
					t.Error("nil message without error")
					return
				}
				local++
			}
			total.Add(local)
		}()
	}
	wg.Wait()
	if got := total.Load(); got != int64(len(wants)) {
		t.Fatalf("concurrently delivered %d messages, want %d", got, len(wants))
	}
}

func TestStreamDecoderConcurrentWriters(t *testing.T) {
	const writers = 8
	const messagesPerWriter = 25
	frames := make([][]byte, writers*messagesPerWriter)
	for i := range frames {
		frames[i] = mustEncode(t, sampleMessage(i))
	}

	decoder := fix44.NewStreamDecoder()
	var wg sync.WaitGroup
	for writer := 0; writer < writers; writer++ {
		wg.Add(1)
		go func(writer int) {
			defer wg.Done()
			for i := 0; i < messagesPerWriter; i++ {
				frame := frames[writer*messagesPerWriter+i]
				if _, err := decoder.Write(frame); err != nil {
					t.Errorf("concurrent Write: %v", err)
					return
				}
			}
		}(writer)
	}
	wg.Wait()

	if err := decoder.Close(); err != nil {
		t.Fatal(err)
	}
	messages, errs := drainDecoder(t, decoder)
	if len(errs) != 0 {
		t.Fatalf("concurrent writers produced errors: %v", errs)
	}
	if len(messages) != writers*messagesPerWriter {
		t.Fatalf("delivered %d messages, want %d", len(messages), writers*messagesPerWriter)
	}
}

func TestConcurrentStatelessCodec(t *testing.T) {
	messages := []*fix44.Message{sampleMessage(1), sampleMessage(2), sampleMessage(3), sampleMessage(4)}
	var wg sync.WaitGroup
	for goroutine := 0; goroutine < 8; goroutine++ {
		wg.Add(1)
		go func(id int) {
			defer wg.Done()
			for i := 0; i < 250; i++ {
				want := messages[(id+i)%len(messages)]
				frame, err := fix44.Encode(want)
				if err != nil {
					t.Errorf("Encode: %v", err)
					return
				}
				got, err := fix44.Decode(frame)
				if err != nil {
					t.Errorf("Decode: %v", err)
					return
				}
				assertSameFields(t, got, want)
			}
		}(goroutine)
	}
	wg.Wait()
}

type oneByteReader struct {
	data []byte
	pos  int
}

func (r *oneByteReader) Read(p []byte) (int, error) {
	if r.pos >= len(r.data) {
		return 0, io.EOF
	}
	if len(p) == 0 {
		return 0, nil
	}
	p[0] = r.data[r.pos]
	r.pos++
	return 1, nil
}

func TestReaderByteAtATime(t *testing.T) {
	_, wants := buildSampleStream(t, 20)
	var stream []byte
	for _, message := range wants {
		stream = append(stream, mustEncode(t, message)...)
	}
	reader := fix44.NewReader(&oneByteReader{data: stream})
	for i, want := range wants {
		message, err := reader.ReadMessage()
		if err != nil {
			t.Fatalf("ReadMessage %d: %v", i, err)
		}
		assertSameFields(t, message, want)
	}
	if _, err := reader.ReadMessage(); !errors.Is(err, io.EOF) {
		t.Fatalf("final ReadMessage error = %v, want io.EOF", err)
	}
}

func mutateTag9Length(t *testing.T, frame []byte, newLength int) []byte {
	t.Helper()
	prefixLength := len(fix44.BeginPrefix)
	if len(frame) < prefixLength+4 || frame[prefixLength] != '9' || frame[prefixLength+1] != '=' {
		t.Fatalf("frame does not contain tag 9 after begin prefix: %q", frame)
	}
	digitsStart := prefixLength + 2
	sohRelative := bytes.IndexByte(frame[digitsStart:], fix44.SOH)
	if sohRelative < 0 {
		t.Fatal("tag 9 has no SOH")
	}
	digitsEnd := digitsStart + sohRelative
	newDigits := []byte(strconv.Itoa(newLength))
	if len(newDigits) != digitsEnd-digitsStart {
		t.Fatalf("test mutation requires same digit count: old=%q new=%q",
			frame[digitsStart:digitsEnd], newDigits)
	}
	result := append([]byte(nil), frame...)
	copy(result[digitsStart:digitsEnd], newDigits)
	return result
}

func buildFrameWithBody(t *testing.T, body []byte) []byte {
	t.Helper()
	return buildWireFrame(t, body, true)
}

func buildTag9FrameWithBody(t *testing.T, body []byte) []byte {
	t.Helper()
	return buildWireFrame(t, body, false)
}

func buildWireFrame(t *testing.T, body []byte, includeBegin bool) []byte {
	t.Helper()
	var frame []byte
	if includeBegin {
		frame = append(frame, []byte(fix44.BeginPrefix)...)
	}
	frame = append(frame, "9="...)
	frame = strconv.AppendInt(frame, int64(len(body)), 10)
	frame = append(frame, fix44.SOH)
	frame = append(frame, body...)
	sum := fix44.Checksum(frame)
	frame = append(frame, "10="...)
	frame = append(frame, byte('0'+sum/100), byte('0'+(sum/10)%10), byte('0'+sum%10))
	frame = append(frame, fix44.SOH)
	return frame
}
