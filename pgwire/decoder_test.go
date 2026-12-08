package pgwire

import (
	"bytes"
	"errors"
	"math/rand"
	"testing"
)

// ---- stream construction helpers ----

func labeledFrame(_ *testing.T, tag Tag, payload []byte) []byte {
	out := make([]byte, 5+len(payload))
	out[0] = byte(tag)
	out[1] = byte((len(payload) + 4) >> 24)
	out[2] = byte((len(payload) + 4) >> 16)
	out[3] = byte((len(payload) + 4) >> 8)
	out[4] = byte(len(payload) + 4)
	copy(out[5:], payload)
	return out
}

func startupFrame(payload []byte) []byte {
	out := make([]byte, 4+len(payload))
	total := uint32(4 + len(payload))
	out[0] = byte(total >> 24)
	out[1] = byte(total >> 16)
	out[2] = byte(total >> 8)
	out[3] = byte(total)
	copy(out[4:], payload)
	return out
}

type seqItem struct {
	tag  Tag
	kind FrameKind
	err  error
	data []byte
}

// drain consumes every currently available frame/error. ErrNeedMoreData
// ends the drain; any other error aborts the test.
func drain(t *testing.T, d *Decoder) []seqItem {
	t.Helper()
	var got []seqItem
	for {
		f, err := d.Next()
		if errors.Is(err, ErrNeedMoreData) {
			return got
		}
		if err != nil {
			got = append(got, seqItem{err: err})
			continue
		}
		cp := make([]byte, len(f.Payload))
		copy(cp, f.Payload)
		got = append(got, seqItem{tag: f.Tag, kind: f.Kind, data: cp})
	}
}

func feedChunks(t *testing.T, phase Phase, stream []byte, splits []int, maxFrame int) []seqItem {
	t.Helper()
	d := &Decoder{Phase: phase, MaxFrameSize: maxFrame}
	pos := 0
	for _, s := range splits {
		if s <= 0 {
			continue
		}
		end := pos + s
		if end > len(stream) {
			end = len(stream)
		}
		if err := d.Write(stream[pos:end]); err != nil {
			// Hard errors are observable through Next as well.
			break
		}
		pos = end
	}
	if pos < len(stream) {
		_ = d.Write(stream[pos:])
	}
	return drain(t, d)
}

func assertSeqEqual(t *testing.T, want, got []seqItem) {
	t.Helper()
	if len(want) != len(got) {
		t.Fatalf("sequence length: want %d got %d (%+v)", len(want), len(got), got)
	}
	for i := range want {
		w, g := want[i], got[i]
		if !errors.Is(w.err, g.err) && !(w.err == nil && g.err == nil) {
			t.Fatalf("item %d err: want %v got %v", i, w.err, g.err)
		}
		if w.err != nil {
			continue
		}
		if w.tag != g.tag || w.kind != g.kind || !bytes.Equal(w.data, g.data) {
			t.Fatalf("item %d frame mismatch:\n want tag=%c kind=%d data=%x\n got  tag=%c kind=%d data=%x",
				i, w.tag, w.kind, w.data, g.tag, g.kind, g.data)
		}
	}
}

// ---- framing ----

func TestLabeledRoundTripAllChunks(t *testing.T) {
	stream := bytes.Join([][]byte{
		labeledFrame(t, TagQuery, []byte("SELECT 1\x00")),
		labeledFrame(t, TagSync, nil),
		labeledFrame(nil, TagParse, []byte{'p', 0, 'S', 'E', 'L', 'E', 'C', 'T', ' ', '2', 0, 0, 0}),
		labeledFrame(t, TagTerminate, nil),
	}, nil)

	want := feedChunks(t, PhaseNormal, stream, nil, 0)
	if len(want) != 4 {
		t.Fatalf("want 4 frames, got %d", len(want))
	}

	rng := rand.New(rand.NewSource(1))
	for iter := 0; iter < 200; iter++ {
		var splits []int
		pos := 0
		for pos < len(stream) {
			s := rng.Intn(7) + 1
			splits = append(splits, s)
			pos += s
		}
		got := feedChunks(t, PhaseNormal, stream, splits, 0)
		assertSeqEqual(t, want, got)
	}
}

func TestStartupAndNegotiation(t *testing.T) {
	ssl := startupFrame([]byte{0x04, 0xd2, 0x16, 0x2f}) // 80877103
	startup := startupFrame(append(
		[]byte{0x00, 0x03, 0x00, 0x00},
		[]byte("user\x00postgres\x00database\x00demo\x00\x00")...))
	stream := bytes.Join([][]byte{ssl, startup, Negotiation(NegotiateSSL)}, nil)

	d := &Decoder{Phase: PhaseStartup}
	if err := d.Write(stream); err != nil {
		t.Fatal(err)
	}
	items := drain(t, d)
	if len(items) != 3 {
		t.Fatalf("want 3 items, got %d", len(items))
	}
	if items[0].kind != KindStartup || items[0].data[0] != 0x04 {
		t.Fatalf("bad ssl request frame: %+v", items[0])
	}
	f0 := Frame{Kind: KindStartup, Payload: items[0].data}
	if f0.StartupCode() != SSLRequestCode {
		t.Fatalf("ssl code = %d", f0.StartupCode())
	}
	if items[1].kind != KindStartup {
		t.Fatalf("want startup kind, got %d", items[1].kind)
	}
	version, params, err := ParseStartup(items[1].data)
	if err != nil {
		t.Fatal(err)
	}
	if version != ProtocolVersion || params["user"] != "postgres" || params["database"] != "demo" {
		t.Fatalf("startup parse: v=%d params=%v", version, params)
	}
	if items[2].kind != KindNegotiation || items[2].data[0] != NegotiateSSL {
		t.Fatalf("bad negotiation item: %+v", items[2])
	}
}

func TestBadLengthHardErrorAndReset(t *testing.T) {
	// Labelled frame declaring length 3 (< 4).
	bad := []byte{'Q', 0, 0, 0, 3, 'x', 'y', 'z'}
	d := &Decoder{Phase: PhaseNormal}
	if err := d.Write(bad); !errors.Is(err, ErrBadLength) {
		t.Fatalf("want ErrBadLength, got %v", err)
	}
	if !IsFatal(errOrNil(d)) {
		t.Fatal("expected fatal state")
	}
	if _, err := d.Next(); !errors.Is(err, ErrBadLength) {
		t.Fatalf("Next after hard error: %v", err)
	}
	// Reset restores service; subsequent good frames decode cleanly.
	d.Reset()
	good := labeledFrame(t, TagSync, nil)
	if err := d.Write(good); err != nil {
		t.Fatal(err)
	}
	items := drain(t, d)
	if len(items) != 1 || items[0].tag != TagSync {
		t.Fatalf("post-reset decode failed: %+v", items)
	}

	// Startup phase: length 7 (< 8) is a hard error.
	d2 := &Decoder{Phase: PhaseStartup}
	if err := d2.Write([]byte{0, 0, 0, 7, 1, 2, 3}); !errors.Is(err, ErrBadLength) {
		t.Fatalf("startup short length: %v", err)
	}
}

func errOrNil(d *Decoder) error { return d.HardErr() }

func TestOversizeDrainAndResume(t *testing.T) {
	const limit = 32
	big := make([]byte, 40)
	big[0] = 'D'
	// length = 39 -> total 40 > 32
	big[1], big[2], big[3], big[4] = 0, 0, 0, 39
	good := labeledFrame(t, TagSync, nil)
	stream := append(append([]byte{}, big...), good...)

	d := &Decoder{Phase: PhaseNormal, MaxFrameSize: limit}
	var sawOversize bool
	// Feed one byte at a time to exercise incremental draining.
	for i := 0; i < len(stream); i++ {
		if err := d.Write(stream[i : i+1]); err != nil {
			t.Fatalf("unexpected hard error: %v", err)
		}
		for {
			f, err := d.Next()
			if errors.Is(err, ErrNeedMoreData) {
				break
			}
			if errors.Is(err, ErrFrameTooLarge) {
				sawOversize = true
				continue
			}
			if err != nil {
				t.Fatal(err)
			}
			if f.Tag != TagSync {
				t.Fatalf("unexpected tag %c", f.Tag)
			}
		}
	}
	if !sawOversize {
		t.Fatal("ErrFrameTooLarge never surfaced")
	}
	if _, _, oversize, _ := d.Stats(); oversize != 1 {
		t.Fatalf("oversize count = %d", oversize)
	}
	if err := d.InputEOF(); err != nil {
		t.Fatalf("clean EOF expected, got %v", err)
	}
}

func TestTruncatedAndCopyAbort(t *testing.T) {
	d := &Decoder{Phase: PhaseNormal}
	partial := []byte{'Q', 0, 0, 0, 10, 'a', 'b'}
	if err := d.Write(partial); err != nil {
		t.Fatal(err)
	}
	if err := d.InputEOF(); !errors.Is(err, ErrTruncated) {
		t.Fatalf("want ErrTruncated, got %v", err)
	}

	// Copy opens then the stream ends without CopyDone.
	d2 := &Decoder{Phase: PhaseNormal, TrackCopy: true}
	copyOpen := labeledFrame(t, TagCopyOutResponse, []byte{0, 1, 0, 0})
	data := labeledFrame(t, TagCopyData, []byte("row1"))
	_ = d2.Write(copyOpen)
	_ = d2.Write(data)
	_ = drain(t, d2)
	if !d2.InCopy() {
		t.Fatal("copy should be active")
	}
	if err := d2.InputEOF(); !errors.Is(err, ErrCopyAborted) {
		t.Fatalf("want ErrCopyAborted, got %v", err)
	}

	// CopyDone closes cleanly.
	done := labeledFrame(t, TagCopyDone, nil)
	_ = d2.Write(done)
	_ = drain(t, d2)
	if d2.InCopy() {
		t.Fatal("copy should be closed after CopyDone")
	}
	if err := d2.InputEOF(); err != nil {
		t.Fatalf("clean EOF expected, got %v", err)
	}
}

func TestZeroStatePollutionAfterGarbage(t *testing.T) {
	rng := rand.New(rand.NewSource(7))
	d := &Decoder{Phase: PhaseNormal, MaxFrameSize: 64}
	for round := 0; round < 50; round++ {
		garbage := make([]byte, rng.Intn(128)+1)
		rng.Read(garbage)
		_ = d.Write(garbage)
		// Consume anything recoverable.
		for {
			if _, err := d.Next(); errors.Is(err, ErrNeedMoreData) || errors.Is(err, ErrHardError) || errors.Is(err, ErrBadLength) {
				break
			}
		}
		d.Reset()

		good := labeledFrame(t, TagReadyForQuery, []byte("I"))
		if err := d.Write(good); err != nil {
			t.Fatalf("round %d: %v", round, err)
		}
		items := drain(t, d)
		if len(items) != 1 || items[0].tag != TagReadyForQuery || string(items[0].data) != "I" {
			t.Fatalf("round %d pollution: %+v", round, items)
		}
	}
}
