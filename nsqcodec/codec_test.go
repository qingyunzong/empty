package nsqcodec

import (
	"bytes"
	"errors"
	"fmt"
	"io"
	"math/rand"
	"reflect"
	"sync"
	"testing"
)

// oneByteReader returns exactly one byte per Read to prove chunk-boundary
// independence.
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

type mpubSnap struct {
	Count    uint32
	Messages [][]byte
}

type snap struct {
	Kind        string
	Offset      int64
	Magic       string
	Command     string
	Line        string
	Args        []string
	Body        []byte
	Topic       string
	RDY         int64
	Timeout     int64
	ID          string
	RawID       string
	MPUB        *mpubSnap
	FrameType   uint32
	FrameData   []byte
	Timestamp   int64
	Attempts    uint16
	MessageID   string
	MessageBody []byte
	Err         string
}

func snapshot(rec *Record) snap {
	s := snap{
		Kind:        rec.Kind.String(),
		Offset:      rec.Offset,
		Magic:       string(rec.Magic),
		Command:     rec.Command,
		Line:        string(rec.Line),
		Body:        cloneBytes(rec.Body),
		Topic:       string(rec.Topic),
		RDY:         rec.RDY,
		Timeout:     rec.Timeout,
		ID:          rec.ID.String(),
		RawID:       string(rec.RawID),
		FrameType:   uint32(rec.FrameType),
		FrameData:   cloneBytes(rec.FrameData),
		Timestamp:   rec.Timestamp,
		Attempts:    rec.Attempts,
		MessageID:   rec.MessageID.String(),
		MessageBody: cloneBytes(rec.MessageBody),
		Err:         errText(rec.Err),
	}
	if len(rec.Args) > 0 {
		s.Args = make([]string, len(rec.Args))
		for i, a := range rec.Args {
			s.Args[i] = string(a)
		}
	}
	if rec.MPUB != nil {
		msgs, err := rec.MPUB.Messages()
		if err != nil {
			s.Err = fmt.Sprintf("mpub iterator: %v", err)
		}
		s.MPUB = &mpubSnap{Count: rec.MPUB.Count, Messages: make([][]byte, len(msgs))}
		for i, m := range msgs {
			s.MPUB.Messages[i] = cloneBytes(m)
		}
	}
	return s
}

func errText(err error) string {
	if err == nil {
		return ""
	}
	return err.Error()
}

func equalMessageSlices(got, want [][]byte) bool {
	if len(got) != len(want) {
		return false
	}
	for i := range got {
		if !bytes.Equal(got[i], want[i]) {
			return false
		}
	}
	return true
}

func drainDecoder(t *testing.T, r io.Reader, cfg Config) []snap {
	t.Helper()
	d := NewDecoder(r, cfg)
	var out []snap
	for {
		rec, err := d.Next()
		if errors.Is(err, io.EOF) {
			break
		}
		if rec != nil {
			out = append(out, snapshot(rec))
		}
		if err != nil {
			t.Fatalf("Decoder.Next unexpected error: %v", err)
		}
	}
	return out
}

func drainStreamChunks(t *testing.T, data []byte, chunkSize int, cfg Config) []snap {
	t.Helper()
	s := NewStream(cfg)
	var out []snap
	drain := func() {
		for {
			rec, err := s.Decode()
			if errors.Is(err, ErrNeedMore) {
				return
			}
			if rec != nil {
				out = append(out, snapshot(rec))
			}
			if err != nil {
				t.Fatalf("Stream.Decode unexpected error: %v", err)
			}
		}
	}
	for off := 0; off < len(data); off += chunkSize {
		end := off + chunkSize
		if end > len(data) {
			end = len(data)
		}
		s.Feed(data[off:end])
		drain()
	}
	drain()
	return out
}

func drainStreamRandom(t *testing.T, data []byte, seed int64, cfg Config) []snap {
	t.Helper()
	rng := rand.New(rand.NewSource(seed))
	s := NewStream(cfg)
	var out []snap
	for off := 0; off < len(data); {
		step := 1 + rng.Intn(4096)
		end := off + step
		if end > len(data) {
			end = len(data)
		}
		s.Feed(data[off:end])
		off = end
		for {
			rec, err := s.Decode()
			if errors.Is(err, ErrNeedMore) {
				break
			}
			if rec != nil {
				out = append(out, snapshot(rec))
			}
			if err != nil {
				t.Fatalf("random stream decode error: %v", err)
			}
		}
	}
	return out
}

func deterministicBody(size int, seed byte) []byte {
	body := make([]byte, size)
	for i := range body {
		body[i] = byte(i*13 + int(seed))
	}
	return body
}

func testMessageID(t *testing.T, token string) MessageID {
	t.Helper()
	id, err := ParseMessageID(token)
	if err != nil {
		t.Fatalf("ParseMessageID(%q): %v", token, err)
	}
	return id
}

func commandFixture(t *testing.T) []byte {
	t.Helper()
	var wire []byte
	wire = AppendMagic(wire)
	wire = append(wire, EncodeIdentify([]byte(`{"client_id":"audit-fixture","version":"1.3.0"}`))...)
	wire = append(wire, EncodePUB("audit.topic", deterministicBody(4096, 1))...)
	mpubMessages := [][]byte{
		nil,
		[]byte("hello mpub"),
		bytes.Repeat([]byte{0x00, 0xff, 0x80, 0x7f, '\n', ' ', '\r', '\t'}, 128),
		[]byte("fourth-sub-message"),
	}
	mpub, err := EncodeMPUB("audit.mpub", mpubMessages)
	if err != nil {
		t.Fatalf("EncodeMPUB: %v", err)
	}
	wire = append(wire, mpub...)
	wire = append(wire, EncodeRDY(1000)...)
	id := testMessageID(t, "0123456789abcdef")
	wire = append(wire, EncodeFIN(id)...)
	wire = append(wire, EncodeCommand(CmdSUB, "audit.topic", "audit-channel")...)
	wire = append(wire, EncodeREQ(id, 30000)...)
	wire = append(wire, EncodeCommand(CmdNOP)...)
	wire = append(wire, EncodeCommand(CmdCLS)...)
	return wire
}

func frameFixture(t *testing.T) []byte {
	t.Helper()
	var wire []byte
	wire = AppendFrame(wire, FrameResponse, []byte("OK"))
	wire = AppendFrame(wire, FrameResponse, []byte(`{"max_rdy_count":1000000,"version":"1.3.0"}`))
	wire = AppendFrame(wire, FrameError, []byte("E_INVALID bad topic name"))
	id1 := testMessageID(t, "0123456789abcdef")
	wire = append(wire, EncodeMessageFrame(1700000000123456789, 3, id1, deterministicBody(1800, 2))...)
	id2 := testMessageID(t, "fedcba9876543210")
	wire = append(wire, EncodeMessageFrame(1700000000987654321, 1, id2, nil)...)
	wire = append(wire, EncodeMessageFrame(1700000000555555555, 7, id1, deterministicBody(100*1024, 3))...)
	return wire
}

func clientCfg() Config { return Config{Mode: ModeClient} }
func serverCfg() Config { return Config{Mode: ModeServer} }

func TestMagicDecodedAndRejected(t *testing.T) {
	wire := commandFixture(t)
	recs := drainDecoder(t, bytes.NewReader(wire), clientCfg())
	if len(recs) == 0 || recs[0].Kind != "magic" || recs[0].Magic != Magic {
		t.Fatalf("first record = %+v, want magic %q", recs, Magic)
	}

	bad := append([]byte("NOPE"), EncodeRDY(1)...)
	d := NewCommandDecoder(bytes.NewReader(bad))
	_, err := d.Next()
	if !errors.Is(err, ErrBadMagic) {
		t.Fatalf("bad magic err = %v, want ErrBadMagic", err)
	}
}

func TestCommandRecords(t *testing.T) {
	recs := drainDecoder(t, bytes.NewReader(commandFixture(t)), clientCfg())
	wantCommands := []string{"magic", CmdIdentify, CmdPUB, CmdMPUB, CmdRDY, CmdFIN, CmdSUB, CmdREQ, CmdNOP, CmdCLS}
	if len(recs) != len(wantCommands) {
		t.Fatalf("got %d records, want %d: %+v", len(recs), len(wantCommands), recs)
	}
	for i, want := range wantCommands {
		if recs[i].Command != want && recs[i].Kind != want {
			t.Fatalf("record %d = kind %q command %q, want %q", i, recs[i].Kind, recs[i].Command, want)
		}
	}

	identify := recs[1]
	if !bytes.Contains(identify.Body, []byte("audit-fixture")) {
		t.Fatalf("IDENTIFY body missing: %q", identify.Body)
	}

	pub := recs[2]
	if pub.Topic != "audit.topic" || len(pub.Body) != 4096 || !bytes.Equal(pub.Body, deterministicBody(4096, 1)) {
		t.Fatalf("PUB record mismatch: topic=%q bodyLen=%d", pub.Topic, len(pub.Body))
	}

	mpub := recs[3]
	if mpub.Topic != "audit.mpub" || mpub.MPUB == nil || mpub.MPUB.Count != 4 {
		t.Fatalf("MPUB header mismatch: %+v", mpub)
	}
	wantMsgs := [][]byte{nil, []byte("hello mpub"), bytes.Repeat([]byte{0x00, 0xff, 0x80, 0x7f, '\n', ' ', '\r', '\t'}, 128), []byte("fourth-sub-message")}
	if mpub.MPUB == nil || !equalMessageSlices(mpub.MPUB.Messages, wantMsgs) {
		t.Fatalf("MPUB messages mismatch: count=%d", len(mpub.MPUB.Messages))
	}

	if recs[4].RDY != 1000 {
		t.Fatalf("RDY = %d", recs[4].RDY)
	}
	fin := recs[5]
	if fin.ID != "0123456789abcdef" || fin.RawID != "0123456789abcdef" {
		t.Fatalf("FIN ID mismatch: ID=%q Raw=%q", fin.ID, fin.RawID)
	}
	if !testMessageID(t, fin.ID).IsHexASCII() {
		t.Fatalf("FIN id not hex ASCII: %q", fin.ID)
	}
	if recs[6].Topic != "audit.topic" || len(recs[6].Args) != 2 || recs[6].Args[1] != "audit-channel" {
		t.Fatalf("SUB mismatch: %+v", recs[6])
	}
	req := recs[7]
	if req.ID != "0123456789abcdef" || req.Timeout != 30000 {
		t.Fatalf("REQ mismatch: id=%q timeout=%d", req.ID, req.Timeout)
	}
}

func TestFrameRecords(t *testing.T) {
	recs := drainDecoder(t, bytes.NewReader(frameFixture(t)), serverCfg())
	if len(recs) != 6 {
		t.Fatalf("got %d frame records: %+v", len(recs), recs)
	}
	if recs[0].FrameType != uint32(FrameResponse) || string(recs[0].FrameData) != "OK" {
		t.Fatalf("response0 = %+v", recs[0])
	}
	if recs[1].FrameType != uint32(FrameResponse) || !bytes.Contains(recs[1].FrameData, []byte(`"version":"1.3.0"`)) {
		t.Fatalf("response1 = %+v", recs[1])
	}
	if recs[2].FrameType != uint32(FrameError) || !bytes.HasPrefix(recs[2].FrameData, []byte("E_INVALID")) {
		t.Fatalf("error frame = %+v", recs[2])
	}
	msg1 := recs[3]
	if msg1.FrameType != uint32(FrameMessage) {
		t.Fatalf("record3 type = %d", msg1.FrameType)
	}
	if msg1.Timestamp != 1700000000123456789 || msg1.Attempts != 3 {
		t.Fatalf("message header mismatch: ts=%d attempts=%d", msg1.Timestamp, msg1.Attempts)
	}
	if msg1.MessageID != "0123456789abcdef" {
		t.Fatalf("message ID = %q", msg1.MessageID)
	}
	if len(msg1.MessageBody) != 1800 || !bytes.Equal(msg1.MessageBody, deterministicBody(1800, 2)) {
		t.Fatalf("message body mismatch len=%d", len(msg1.MessageBody))
	}
	msg2 := recs[4] // empty-body message
	if msg2.MessageID != "fedcba9876543210" || msg2.Attempts != 1 || len(msg2.MessageBody) != 0 {
		t.Fatalf("message2 mismatch: id=%q attempts=%d len=%d", msg2.MessageID, msg2.Attempts, len(msg2.MessageBody))
	}
	msg3 := recs[5] // 100 KiB body
	if msg3.FrameType != uint32(FrameMessage) {
		t.Fatalf("record5 type = %d", msg3.FrameType)
	}
	if msg3.MessageID != "0123456789abcdef" || msg3.Attempts != 7 || len(msg3.MessageBody) != 100*1024 {
		t.Fatalf("message3 mismatch: id=%q attempts=%d len=%d", msg3.MessageID, msg3.Attempts, len(msg3.MessageBody))
	}
	if !bytes.Equal(msg3.MessageBody, deterministicBody(100*1024, 3)) {
		t.Fatal("100 KiB message body content mismatch")
	}
}

func TestByteSplitEquivalence(t *testing.T) {
	cases := []struct {
		name string
		data func(*testing.T) []byte
		cfg  Config
	}{
		{"commands", commandFixture, clientCfg()},
		{"frames", frameFixture, serverCfg()},
	}
	chunkSizes := []int{1, 2, 3, 4, 5, 7, 8, 13, 31, 64, 257, 1024, 4096}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			data := tc.data(t)
			baseline := drainDecoder(t, bytes.NewReader(data), tc.cfg)

			oneByte := drainDecoder(t, &oneByteReader{data: data}, tc.cfg)
			if !reflect.DeepEqual(baseline, oneByte) {
				t.Fatalf("one-byte reader differs from bulk decode\nbaseline=%d records oneByte=%d", len(baseline), len(oneByte))
			}

			for _, size := range chunkSizes {
				got := drainStreamChunks(t, data, size, tc.cfg)
				if !reflect.DeepEqual(baseline, got) {
					t.Fatalf("chunk size %d differs: baseline %d records, chunked %d", size, len(baseline), len(got))
				}
			}
			for seed := int64(1); seed <= 32; seed++ {
				got := drainStreamRandom(t, data, seed*7919, tc.cfg)
				if !reflect.DeepEqual(baseline, got) {
					t.Fatalf("random chunk seed %d differs: baseline %d, got %d", seed, len(baseline), len(got))
				}
			}
		})
	}
}

func TestMPUBIteratorAndParse(t *testing.T) {
	messages := [][]byte{[]byte("a"), []byte("bb"), {}, []byte("dddd")}
	body, err := BuildMPUBBody(messages)
	if err != nil {
		t.Fatal(err)
	}
	count, parsed, err := ParseMPUB(body)
	if err != nil {
		t.Fatal(err)
	}
	if count != 4 || !reflect.DeepEqual(parsed, messages) {
		t.Fatalf("ParseMPUB mismatch count=%d msgs=%v", count, parsed)
	}

	var it MPUB
	it.Count = count
	it.raw = body
	it.pos = 4
	var seen [][]byte
	err = it.ForEach(func(i int, msg []byte) error {
		seen = append(seen, append([]byte(nil), msg...))
		return nil
	})
	if err != nil {
		t.Fatal(err)
	}
	if !equalMessageSlices(seen, messages) {
		t.Fatalf("ForEach mismatch: %v", seen)
	}

	clone := it.Clone()
	clonePos := clone.pos
	clone.Reset()
	if clone.pos != 4 || clonePos != 0 && clonePos != 4 {
		t.Fatalf("Clone position unexpected: %d", clone.pos)
	}
	if !bytes.Equal(clone.raw, body) {
		t.Fatal("Clone did not copy body")
	}
}

func TestMessageIDHelpers(t *testing.T) {
	id, err := ParseMessageID("abcdef0123456789")
	if err != nil {
		t.Fatal(err)
	}
	if id.String() != "abcdef0123456789" || id.Hex() != "61626364656630313233343536373839" {
		t.Fatalf("id forms wrong: %s %s", id.String(), id.Hex())
	}
	if !id.IsHexASCII() {
		t.Fatal("expected hex ASCII")
	}
	if _, err := ParseMessageID("short"); !errors.Is(err, ErrBadMessageID) {
		t.Fatalf("short id err = %v", err)
	}
	if _, err := ParseMessageID("abcdef012345678900"); !errors.Is(err, ErrBadMessageID) {
		t.Fatal("17-byte id should be rejected")
	}
}

func TestFrameSizeIncludesType(t *testing.T) {
	frame := EncodeFrame(FrameResponse, nil)
	if len(frame) != 8 || frame[0] != 0 || frame[3] != 4 {
		t.Fatalf("empty response frame header = % x", frame[:8])
	}
	if got := uint32(frame[4])<<24 | uint32(frame[5])<<16 | uint32(frame[6])<<8 | uint32(frame[7]); got != uint32(FrameResponse) {
		t.Fatalf("frame type bytes = %d", got)
	}
}

// ---- adversarial / safety tests ----

func TestAdversarialHugeFrameLength(t *testing.T) {
	for _, size := range []uint32{0x80000000, 0xFFFFFFFF, 0xFFFFFFF0} {
		t.Run(fmt.Sprintf("size-%08x", size), func(t *testing.T) {
			data := make([]byte, 8)
			data[0] = byte(size >> 24)
			data[1] = byte(size >> 16)
			data[2] = byte(size >> 8)
			data[3] = byte(size)
			s := NewStream(Config{Mode: ModeServer})
			s.Feed(data)
			_, err := s.Decode()
			if !errors.Is(err, ErrFrameTooLarge) {
				t.Fatalf("err = %v, want ErrFrameTooLarge", err)
			}
			if s.Fatal() == nil {
				t.Fatal("stream should be fatal")
			}
			if cap(s.buf) > DefaultReadChunkSize {
				t.Fatalf("buffer cap %d too large after huge declaration", cap(s.buf))
			}
		})
	}

	// A reader that delivers the huge header together with a large payload
	// chunk must still reject at the header without allocating the declared
	// size.
	bigChunk := append([]byte{0xff, 0xff, 0xff, 0xff}, bytes.Repeat([]byte{0xaa}, 64<<10)...)
	d := NewFrameDecoder(bytes.NewReader(bigChunk))
	_, err := d.Next()
	if !errors.Is(err, ErrFrameTooLarge) {
		t.Fatalf("decoder err = %v", err)
	}
	if cap(d.Stream().buf) > 128<<10 {
		t.Fatalf("decoder buffer cap %d unexpectedly large", cap(d.Stream().buf))
	}
}

func TestAdversarialSmallFrameLength(t *testing.T) {
	for _, size := range []uint32{0, 1, 2, 3} {
		data := []byte{byte(size >> 24), byte(size >> 16), byte(size >> 8), byte(size)}
		s := NewStream(Config{Mode: ModeServer})
		s.Feed(data)
		_, err := s.Decode()
		if !errors.Is(err, ErrFrameLength) {
			t.Fatalf("size %d: err = %v, want ErrFrameLength", size, err)
		}
	}
}

func TestAdversarialHugeCommandBodyLength(t *testing.T) {
	data := append([]byte("PUB t\n"), 0xff, 0xff, 0xff, 0xff)
	s := NewStream(Config{Mode: ModeClient, SkipMagic: true})
	s.Feed(data)
	_, err := s.Decode()
	if !errors.Is(err, ErrFrameTooLarge) {
		t.Fatalf("err = %v, want ErrFrameTooLarge", err)
	}
}

func TestAdversarialMPUBOverflow(t *testing.T) {
	t.Run("huge-count", func(t *testing.T) {
		body := make([]byte, 4)
		body[0] = 0xff
		body[1] = 0xff
		body[2] = 0xff
		body[3] = 0xff
		wire := EncodeBodyCommand(CmdMPUB, []string{"t"}, body)
		wire = append(wire, EncodeRDY(7)...)

		d := NewDecoder(bytes.NewReader(wire), Config{Mode: ModeClient, SkipMagic: true})
		rec, err := d.Next()
		if err == nil || !errors.Is(err, ErrMPUBCount) {
			t.Fatalf("MPUB huge count err = %v, want ErrMPUBCount", err)
		}
		if rec == nil || rec.MPUB == nil || rec.MPUB.Count != ^uint32(0) {
			t.Fatalf("record/count not preserved: %+v", rec)
		}
		// The outer framing is intact; decoding must continue.
		next, err := d.Next()
		if err != nil || next == nil || next.Command != CmdRDY || next.RDY != 7 {
			t.Fatalf("resync after MPUB error failed: rec=%+v err=%v", next, err)
		}

		if count, msgs, perr := ParseMPUB(body); perr == nil {
			t.Fatalf("ParseMPUB should reject huge count, got count=%d msgs=%d", count, len(msgs))
		}
	})

	t.Run("sub-length-beyond-outer", func(t *testing.T) {
		body := []byte{0, 0, 0, 1, // count = 1
			0, 0, 1, 244, // declared message length 500 (0x000001f4)
			1, 2, 3, 4, 5, 6, 7, 8, 9, 10} // only 10 bytes present
		_, _, err := ValidateMPUB(body)
		if !errors.Is(err, ErrMPUBBounds) {
			t.Fatalf("err = %v, want ErrMPUBBounds", err)
		}
	})

	t.Run("sum-crosses-boundary", func(t *testing.T) {
		body := []byte{0, 0, 0, 2, // count = 2
			0, 0, 0, 10, // msg0 len 10
			0, 1, 2, 3, 4, 5, 6, 7, 8, 9,
			0, 0, 0, 100, // msg1 len 100
			0, 0, 0, 0,
		}
		_, _, err := ValidateMPUB(body)
		if !errors.Is(err, ErrMPUBBounds) {
			t.Fatalf("err = %v, want ErrMPUBBounds", err)
		}
	})

	t.Run("trailing-bytes", func(t *testing.T) {
		body := []byte{0, 0, 0, 1, // count = 1
			0, 0, 0, 2, 'a', 'b',
			0xde, 0xad,
		}
		_, _, err := ValidateMPUB(body)
		if !errors.Is(err, ErrMPUBCount) {
			t.Fatalf("err = %v, want ErrMPUBCount", err)
		}
	})

	t.Run("count-too-large-for-bytes", func(t *testing.T) {
		body := []byte{0, 0, 0, 100, 0, 0, 0, 0}
		_, _, err := ValidateMPUB(body)
		if !errors.Is(err, ErrMPUBCount) {
			t.Fatalf("err = %v, want ErrMPUBCount", err)
		}
	})
}

func TestAdversarialTruncatedFrame(t *testing.T) {
	// size=100 claims a full frame but only 11 wire bytes exist.
	data := []byte{0, 0, 0, 100, 0, 0, 0, 2, 1, 2, 3}
	d := NewFrameDecoder(bytes.NewReader(data))
	_, err := d.Next()
	if !errors.Is(err, io.ErrUnexpectedEOF) {
		t.Fatalf("err = %v, want io.ErrUnexpectedEOF", err)
	}
}

func TestAdversarialShortMessageLayoutAndResync(t *testing.T) {
	// Frame type Message with only 29 data bytes (fixed header is 30).
	bad := []byte{0, 0, 0, 33, 0, 0, 0, 2}
	bad = append(bad, make([]byte, 29)...)
	good := EncodeResponse("OK")
	data := append(bad, good...)

	d := NewFrameDecoder(bytes.NewReader(data))
	rec, err := d.Next()
	if err == nil || !errors.Is(err, ErrMessageLayout) {
		t.Fatalf("short MESSAGE err = %v, want ErrMessageLayout", err)
	}
	if rec == nil || rec.FrameType != FrameMessage {
		t.Fatalf("bad record = %+v", rec)
	}
	rec2, err := d.Next()
	if err != nil || rec2 == nil || rec2.FrameType != FrameResponse || string(rec2.FrameData) != "OK" {
		t.Fatalf("resync failed: rec=%+v err=%v", rec2, err)
	}
}

func TestAdversarialTruncatedFINID(t *testing.T) {
	data := append(append([]byte{}, EncodeCommand(CmdFIN, "abcd")...), EncodeRDY(1)...)
	d := NewDecoder(bytes.NewReader(data), Config{Mode: ModeClient, SkipMagic: true})
	rec, err := d.Next()
	if err == nil || !errors.Is(err, ErrBadMessageID) {
		t.Fatalf("truncated FIN err = %v, want ErrBadMessageID", err)
	}
	if rec == nil || rec.Command != CmdFIN || string(rec.RawID) != "abcd" || rec.ID != (MessageID{}) {
		t.Fatalf("FIN record = %+v", rec)
	}
	next, err := d.Next()
	if err != nil || next == nil || next.Command != CmdRDY || next.RDY != 1 {
		t.Fatalf("next RDY failed: rec=%+v err=%v", next, err)
	}

	empty := EncodeCommand(CmdFIN)
	d2 := NewDecoder(bytes.NewReader(empty), Config{Mode: ModeClient, SkipMagic: true})
	rec, err = d2.Next()
	if err == nil || !errors.Is(err, ErrBadMessageID) {
		t.Fatalf("empty FIN err = %v", err)
	}
}

func TestAdversarialLineFlood(t *testing.T) {
	data := bytes.Repeat([]byte("A"), MaxCommandLine+1024)
	s := NewStream(Config{Mode: ModeClient, SkipMagic: true})
	s.Feed(data)
	_, err := s.Decode()
	if !errors.Is(err, ErrLineTooLong) {
		t.Fatalf("line flood err = %v, want ErrLineTooLong", err)
	}
}

func TestBoundaryConfiguredLimit(t *testing.T) {
	cfg := Config{Mode: ModeServer, MaxFrameSize: 4096}
	okFrame := EncodeFrame(FrameResponse, make([]byte, 4092)) // size == 4096
	d := NewDecoder(bytes.NewReader(okFrame), cfg)
	rec, err := d.Next()
	if err != nil || rec == nil || len(rec.FrameData) != 4092 {
		t.Fatalf("frame at limit failed: rec=%+v err=%v", rec, err)
	}

	overFrame := EncodeFrame(FrameResponse, make([]byte, 4093)) // size == 4097
	d = NewDecoder(bytes.NewReader(overFrame), cfg)
	_, err = d.Next()
	if !errors.Is(err, ErrFrameTooLarge) {
		t.Fatalf("over-limit frame err = %v", err)
	}

	clientOK := EncodePUB("t", make([]byte, 4096))
	dc := NewDecoder(bytes.NewReader(clientOK), Config{Mode: ModeClient, SkipMagic: true, MaxFrameSize: 4096})
	rec, err = dc.Next()
	if err != nil || rec == nil || len(rec.Body) != 4096 {
		t.Fatalf("client body at limit failed: %+v err=%v", rec, err)
	}

	clientOver := EncodePUB("t", make([]byte, 4097))
	dc = NewDecoder(bytes.NewReader(clientOver), Config{Mode: ModeClient, SkipMagic: true, MaxFrameSize: 4096})
	_, err = dc.Next()
	if !errors.Is(err, ErrFrameTooLarge) {
		t.Fatalf("client over-limit body err = %v", err)
	}
}

func TestDefault16MiBFrameBufferBound(t *testing.T) {
	if testing.Short() {
		t.Skip("16 MiB boundary test")
	}
	body := make([]byte, DefaultMaxFrameSize)
	for i := range body {
		body[i] = byte(i)
	}
	wire := EncodePUB("big.topic", body)
	d := NewCommandDecoder(bytes.NewReader(append([]byte(Magic), wire...)))
	rec, err := d.Next() // magic
	if err != nil || rec == nil || rec.Kind != KindMagic {
		t.Fatalf("magic: rec=%+v err=%v", rec, err)
	}
	rec, err = d.Next() // PUB
	if err != nil || rec == nil {
		t.Fatalf("16MiB PUB: rec=%+v err=%v", rec, err)
	}
	if len(rec.Body) != DefaultMaxFrameSize {
		t.Fatalf("body len = %d, want %d", len(rec.Body), DefaultMaxFrameSize)
	}
	if !bytes.Equal(rec.Body, body) {
		t.Fatal("16MiB body content mismatch")
	}
	if cap(d.Stream().buf) > DefaultMaxFrameSize+4096 {
		t.Fatalf("frame buffer cap = %d exceeds 16 MiB + slack", cap(d.Stream().buf))
	}
}

func TestConcurrentIndependentDecoders(t *testing.T) {
	cmdData := commandFixture(t)
	frameData := frameFixture(t)
	mpubBody, err := BuildMPUBBody([][]byte{[]byte("x"), []byte("yy"), deterministicBody(128, 9)})
	if err != nil {
		t.Fatal(err)
	}

	const goroutines = 16
	const iterations = 25
	var wg sync.WaitGroup
	var mu sync.Mutex
	var errs []error
	recordErr := func(format string, args ...any) {
		mu.Lock()
		errs = append(errs, fmt.Errorf(format, args...))
		mu.Unlock()
	}
	for g := 0; g < goroutines; g++ {
		wg.Add(1)
		go func(seed int) {
			defer wg.Done()
			for i := 0; i < iterations; i++ {
				d := NewDecoder(bytes.NewReader(cmdData), Config{Mode: ModeClient})
				for {
					rec, err := d.Next()
					if errors.Is(err, io.EOF) {
						break
					}
					if err != nil {
						recordErr("cmd g=%d i=%d: %v", seed, i, err)
						break
					}
					if rec == nil {
						recordErr("cmd nil record g=%d", seed)
						break
					}
					if rec.MPUB != nil {
						if _, perr := rec.MPUB.Messages(); perr != nil {
							recordErr("mpub messages g=%d i=%d: %v", seed, i, perr)
						}
					}
				}

				fd := NewFrameDecoder(bytes.NewReader(frameData))
				for {
					rec, err := fd.Next()
					if errors.Is(err, io.EOF) {
						break
					}
					if err != nil {
						recordErr("frame g=%d i=%d: %v", seed, i, err)
						break
					}
					if rec == nil {
						recordErr("frame nil record g=%d", seed)
						break
					}
				}

				if _, _, perr := ParseMPUB(mpubBody); perr != nil {
					recordErr("ParseMPUB g=%d i=%d: %v", seed, i, perr)
				}
				if _, perr := EncodeMPUB("t", [][]byte{[]byte("a"), []byte("bb")}); perr != nil {
					recordErr("EncodeMPUB g=%d i=%d: %v", seed, i, perr)
				}
				if _, perr := ParseMessageID("0123456789abcdef"); perr != nil {
					recordErr("ParseMessageID g=%d i=%d: %v", seed, i, perr)
				}
			}
		}(g)
	}
	wg.Wait()
	mu.Lock()
	defer mu.Unlock()
	for _, err := range errs {
		t.Error(err)
	}
}

func TestRecordCloneIndependent(t *testing.T) {
	data := commandFixture(t)
	baseline := drainDecoder(t, bytes.NewReader(data), clientCfg())

	d := NewDecoder(bytes.NewReader(data), clientCfg())
	var mpubClone *Record
	for i := 0; i < 4; i++ {
		rec, err := d.Next()
		if err != nil {
			t.Fatalf("advance to MPUB: %v", err)
		}
		if i == 3 {
			mpubClone = rec.Clone()
		}
	}
	// Continue decoding and reuse the internal record; the clone must keep
	// its own data.
	for {
		if _, err := d.Next(); errors.Is(err, io.EOF) {
			break
		} else if err != nil {
			t.Fatal(err)
		}
	}
	if !reflect.DeepEqual(snapshot(mpubClone), baseline[3]) {
		t.Fatal("cloned MPUB record differs from baseline snapshot")
	}
	if mpubClone.MPUB == nil || mpubClone.MPUB.Count != 4 {
		t.Fatalf("cloned MPUB lost structure: %+v", mpubClone.MPUB)
	}
	first := mpubClone.MPUB.raw[0]
	mpubClone.Body[0] ^= 0xff
	if mpubClone.MPUB.raw[0] != first {
		t.Fatal("MPUB clone storage aliases Record.Body storage")
	}
}

func TestDecodeAllBatch(t *testing.T) {
	data := commandFixture(t)
	records, err := DecodeAll(data, clientCfg())
	if err != nil {
		t.Fatalf("DecodeAll: %v", err)
	}
	if len(records) != 10 {
		t.Fatalf("DecodeAll returned %d records, want 10", len(records))
	}
	if records[0].Kind != KindMagic || records[3].MPUB == nil || records[3].MPUB.Count != 4 {
		t.Fatalf("batch records malformed: %+v", records[0])
	}

	// DecodeAll keeps going after semantic violations and returns the
	// cloned records with their errors.
	badMPUB := EncodeBodyCommand(CmdMPUB, []string{"t"}, []byte{0xff, 0xff, 0xff, 0xff})
	goodRDY := EncodeRDY(9)
	mixed := append(append([]byte(Magic), badMPUB...), goodRDY...)
	records, err = DecodeAll(mixed, clientCfg())
	if err != nil {
		t.Fatalf("DecodeAll should not return a fatal error for semantic MPUB: %v", err)
	}
	if len(records) != 3 { // magic, bad MPUB, RDY
		t.Fatalf("expected 3 records, got %d", len(records))
	}
	if records[1].Err == nil || !errors.Is(records[1].Err, ErrMPUBCount) {
		t.Fatalf("bad MPUB record missing semantic error: %+v", records[1].Err)
	}
	if records[2].Command != CmdRDY || records[2].RDY != 9 {
		t.Fatalf("RDY after bad MPUB missing: %+v", records[2])
	}

	// A fatal oversized length is returned with the records before it.
	fatalCmd := append([]byte("PUB t\n"), 0xff, 0xff, 0xff, 0xff)
	fatalData := append([]byte(Magic), fatalCmd...)
	records, err = DecodeAll(fatalData, clientCfg())
	if !IsFatalError(err) || !errors.Is(err, ErrFrameTooLarge) {
		t.Fatalf("expected fatal ErrFrameTooLarge, got records=%d err=%v", len(records), err)
	}

	// Server mode rejects a bare huge frame header directly.
	_, err = DecodeAll([]byte{0xff, 0xff, 0xff, 0xff}, serverCfg())
	if !errors.Is(err, ErrFrameTooLarge) {
		t.Fatalf("server huge header err = %v", err)
	}
}

func TestIsFatalErrorClassification(t *testing.T) {
	fatal := []error{ErrBadMagic, ErrFrameTooLarge, ErrFrameLength, ErrLineTooLong, io.ErrUnexpectedEOF}
	for _, err := range fatal {
		if !IsFatalError(err) {
			t.Errorf("%v should be fatal", err)
		}
	}
	semantic := []error{ErrMPUBBounds, ErrMPUBCount, ErrMessageLayout, ErrBadMessageID, ErrUnknownFrameType, ErrEmptyLine}
	for _, err := range semantic {
		if IsFatalError(err) {
			t.Errorf("%v should be non-fatal", err)
		}
	}
	if IsFatalError(nil) {
		t.Error("nil is not fatal")
	}
}
