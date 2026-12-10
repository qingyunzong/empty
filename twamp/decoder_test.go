package twamp

import (
	"bytes"
	"errors"
	"fmt"
	"io"
	"math/rand"
	"reflect"
	"testing"
)

// ---- chunked readers that model whole / random-chunk / byte-at-a-time input ----

type randomChunkReader struct {
	data []byte
	pos  int
	rng  *rand.Rand
	max  int
}

func (r *randomChunkReader) Read(p []byte) (int, error) {
	if r.pos >= len(r.data) {
		return 0, io.EOF
	}
	n := r.rng.Intn(r.max) + 1
	if n > len(p) {
		n = len(p)
	}
	if remain := len(r.data) - r.pos; n > remain {
		n = remain
	}
	copy(p, r.data[r.pos:r.pos+n])
	r.pos += n
	return n, nil
}

type byteAtATimeReader struct {
	data []byte
	pos  int
}

func (r *byteAtATimeReader) Read(p []byte) (int, error) {
	if r.pos >= len(r.data) {
		return 0, io.EOF
	}
	p[0] = r.data[r.pos]
	r.pos++
	return 1, nil
}

type traceEntry struct {
	Kind    string
	ErrKind string
	Offset  int64
	Field   string
}

func traceFor(t *testing.T, data []byte, profile Profile, makeReader func([]byte) io.Reader) []traceEntry {
	t.Helper()
	dec := NewDecoder(makeReader(data), WithProfile(profile))
	var trace []traceEntry
	for i := 0; i < 100000; i++ {
		msg, err := dec.Decode()
		if err == nil {
			trace = append(trace, traceEntry{Kind: msg.Kind().String()})
			continue
		}
		if errors.Is(err, io.EOF) {
			trace = append(trace, traceEntry{Kind: "EOF"})
			break
		}
		entry := traceEntry{Kind: "ERROR"}
		var pe *ProtocolError
		if errors.As(err, &pe) {
			entry.ErrKind = sentinelName(pe.Kind)
			entry.Offset = pe.Offset
			entry.Field = pe.Field
		} else {
			entry.ErrKind = err.Error()
		}
		trace = append(trace, entry)
		if dec.Sticky() != nil {
			break
		}
	}
	return trace
}

func sentinelName(err error) string {
	switch {
	case errors.Is(err, ErrTruncated):
		return "ErrTruncated"
	case errors.Is(err, ErrLength):
		return "ErrLength"
	case errors.Is(err, ErrReserved):
		return "ErrReserved"
	case errors.Is(err, ErrMode):
		return "ErrMode"
	case errors.Is(err, ErrAccept):
		return "ErrAccept"
	case errors.Is(err, ErrCommand):
		return "ErrCommand"
	case errors.Is(err, ErrBufferLimit):
		return "ErrBufferLimit"
	case errors.Is(err, ErrPhase):
		return "ErrPhase"
	default:
		return err.Error()
	}
}

// assertChunkEquivalence runs the same stream through whole-buffer, many
// seeded random chunkings and byte-at-a-time readers and requires identical
// message/error traces.
func assertChunkEquivalence(t *testing.T, name string, data []byte, profile Profile) {
	t.Helper()
	whole := traceFor(t, data, profile, func(b []byte) io.Reader { return bytes.NewReader(b) })
	bytewise := traceFor(t, data, profile, func(b []byte) io.Reader { return &byteAtATimeReader{data: b} })
	if !reflect.DeepEqual(whole, bytewise) {
		t.Fatalf("%s: whole vs byte-at-a-time trace mismatch\nwhole=%#v\nbyte =%#v", name, whole, bytewise)
	}
	for seed := int64(1); seed <= 24; seed++ {
		random := traceFor(t, data, profile, func(b []byte) io.Reader {
			return &randomChunkReader{data: b, rng: rand.New(rand.NewSource(seed*1009 + 7)), max: 37}
		})
		if !reflect.DeepEqual(whole, random) {
			t.Fatalf("%s: random seed %d trace mismatch\nwhole=%#v\nrandom=%#v", name, seed, whole, random)
		}
	}
}

func TestChunkEquivalenceCanonicalScript(t *testing.T) {
	script := canonicalScript(t)
	assertChunkEquivalence(t, "canonical", script, ProfileCanonical)

	wantKinds := []string{
		KindServerGreeting.String(), KindClientResponse.String(), KindServerStart.String(),
		KindRequestSession.String(), KindAcceptSession.String(),
		KindStartSessions.String(), KindStopSessions.String(), "EOF",
	}
	whole := traceFor(t, script, ProfileCanonical, func(b []byte) io.Reader { return bytes.NewReader(b) })
	var gotKinds []string
	for _, e := range whole {
		gotKinds = append(gotKinds, e.Kind)
	}
	if !reflect.DeepEqual(gotKinds, wantKinds) {
		t.Fatalf("canonical sequence = %v, want %v", gotKinds, wantKinds)
	}
}

func TestChunkEquivalenceServerDirectionWithMalformed(t *testing.T) {
	frames := mustCanonicalMessages(t)
	var stream []byte
	stream = append(stream, frames[0]...) // valid greeting
	stream = append(stream, frames[2]...) // valid ServerStart (Accept OK)

	acceptOK := frames[4]
	stream = append(stream, acceptOK...) // valid Accept OK

	badAcceptCode := make([]byte, AcceptSessionSize)
	badAcceptCode[0] = 99 // abnormal session accept code
	stream = append(stream, badAcceptCode...)

	legalReject := make([]byte, AcceptSessionSize)
	legalReject[0] = byte(AcceptNotSupported) // code 3 is a defined rejection
	stream = append(stream, legalReject...)

	badMBZ := append([]byte{}, acceptOK...)
	badMBZ[1] = 0x01 // reserved byte non-zero
	stream = append(stream, badMBZ...)

	stream = append(stream, acceptOK...) // final valid accept

	assertChunkEquivalence(t, "server-malformed", stream, ProfileServer)

	trace := traceFor(t, stream, ProfileServer, func(b []byte) io.Reader { return bytes.NewReader(b) })
	want := []traceEntry{
		{Kind: KindServerGreeting.String()},
		{Kind: KindServerStart.String()},
		{Kind: KindAcceptSession.String()},
		{Kind: "ERROR", ErrKind: "ErrAccept", Offset: int64(len(frames[0]) + len(frames[2]) + AcceptSessionSize), Field: "accept-session.accept"},
		{Kind: KindAcceptSession.String()}, // code 3 decodes
		{Kind: "ERROR", ErrKind: "ErrReserved", Offset: int64(len(frames[0]) + len(frames[2]) + 3*AcceptSessionSize), Field: "accept-session.mbz"},
		{Kind: KindAcceptSession.String()},
		{Kind: "EOF"},
	}
	if !reflect.DeepEqual(trace, want) {
		t.Fatalf("server trace mismatch\n got=%#v\nwant=%#v", trace, want)
	}
}

func TestChunkEquivalenceClientDirectionWithMalformed(t *testing.T) {
	frames := mustCanonicalMessages(t)
	var stream []byte
	stream = append(stream, frames[1]...) // ClientResponse
	stream = append(stream, frames[3]...) // Request
	stream = append(stream, frames[5]...) // Start

	badStop := append([]byte{}, frames[6]...)
	badStop[1] = 0xFF // Reserved[0] non-zero
	stream = append(stream, badStop...)

	stream = append(stream, frames[6]...) // valid Stop

	truncatedStop := []byte{CommandStopSessions, 0, 0, 0, 0, 0, 0, 0} // 8 of 32
	stream = append(stream, truncatedStop...)

	assertChunkEquivalence(t, "client-malformed-truncated", stream, ProfileClient)

	trace := traceFor(t, stream, ProfileClient, func(b []byte) io.Reader { return bytes.NewReader(b) })
	if len(trace) < 6 {
		t.Fatalf("unexpected trace: %#v", trace)
	}
	if trace[0].Kind != KindClientResponse.String() || trace[1].Kind != KindRequestSession.String() ||
		trace[2].Kind != KindStartSessions.String() {
		t.Fatalf("prefix sequence wrong: %#v", trace[:3])
	}
	if trace[3].ErrKind != "ErrReserved" || trace[3].Offset != int64(len(frames[1])+len(frames[3])+len(frames[5])) {
		t.Fatalf("bad stop boundary wrong: %#v", trace[3])
	}
	if trace[4].Kind != KindStopSessions.String() {
		t.Fatalf("valid stop after error missing: %#v", trace[4])
	}
	last := trace[len(trace)-1]
	if last.ErrKind != "ErrTruncated" {
		t.Fatalf("final entry want ErrTruncated, got %#v (trace=%#v)", last, trace)
	}
}

func TestChunkEquivalenceRandomBytes(t *testing.T) {
	rng := rand.New(rand.NewSource(424242))
	data := make([]byte, 600)
	_, _ = rng.Read(data)
	for _, profile := range []Profile{ProfileCanonical, ProfileServer, ProfileClient} {
		assertChunkEquivalence(t, fmt.Sprintf("random-%d", profile), data, profile)
	}
}

func TestByteAtATimeEveryCanonicalFrameBoundary(t *testing.T) {
	// Feed the canonical script one byte at a time and collect messages via
	// DecodeAll; the result must equal whole-buffer DecodeAll.
	script := canonicalScript(t)
	whole, err := NewDecoder(bytes.NewReader(script), WithProfile(ProfileCanonical)).DecodeAll()
	if err != nil {
		t.Fatal(err)
	}
	bytewise, err := NewDecoder(&byteAtATimeReader{data: script}, WithProfile(ProfileCanonical)).DecodeAll()
	if err != nil {
		t.Fatal(err)
	}
	if len(whole) != len(bytewise) {
		t.Fatalf("message count %d vs %d", len(whole), len(bytewise))
	}
	for i := range whole {
		wb, _ := whole[i].MarshalBinary()
		bb, _ := bytewise[i].MarshalBinary()
		if !bytes.Equal(wb, bb) {
			t.Fatalf("message %d differs between feeds", i)
		}
	}
}

func TestUnknownCommandIsTerminalAndChunkIndependent(t *testing.T) {
	frames := mustCanonicalMessages(t)
	stream := append(append([]byte{}, frames[1]...), frames[3]...)
	stream = append(stream, 0x07, 0x00, 0x00) // experimentation command 6? 0x07 is Start-N (RFC5938) unknown to core decoder

	for _, makeReader := range []func([]byte) io.Reader{
		func(b []byte) io.Reader { return bytes.NewReader(b) },
		func(b []byte) io.Reader { return &byteAtATimeReader{data: b} },
		func(b []byte) io.Reader {
			return &randomChunkReader{data: b, rng: rand.New(rand.NewSource(99)), max: 3}
		},
	} {
		dec := NewDecoder(makeReader(stream), WithProfile(ProfileClient))
		var kinds []string
		var cmdErr *ProtocolError
		for {
			m, err := dec.Decode()
			if err == nil {
				kinds = append(kinds, m.Kind().String())
				continue
			}
			if errors.Is(err, io.EOF) {
				t.Fatalf("expected command error, got EOF; kinds=%v", kinds)
			}
			if !errors.Is(err, ErrCommand) {
				t.Fatalf("want ErrCommand, got %v", err)
			}
			errors.As(err, &cmdErr)
			break
		}
		if !reflect.DeepEqual(kinds, []string{KindClientResponse.String(), KindRequestSession.String()}) {
			t.Fatalf("kinds=%v", kinds)
		}
		wantOffset := int64(len(frames[1]) + len(frames[3]))
		if cmdErr.Offset != wantOffset {
			t.Fatalf("command error offset=%d want %d", cmdErr.Offset, wantOffset)
		}
		if dec.Sticky() == nil {
			t.Fatal("unknown command must be sticky")
		}
	}
}

func TestMaxBufferCapEnforced(t *testing.T) {
	script := canonicalScript(t)

	// Cap smaller than the largest frame (176) eventually rejects.
	dec := NewDecoder(bytes.NewReader(script), WithProfile(ProfileCanonical), WithMaxBuffer(64))
	var lastErr error
	for i := 0; i < 20; i++ {
		_, err := dec.Decode()
		if err != nil {
			lastErr = err
			break
		}
	}
	if !errors.Is(lastErr, ErrBufferLimit) {
		t.Fatalf("want ErrBufferLimit with cap 64, got %v", lastErr)
	}

	// Cap exactly equal to the largest frame allows the whole script.
	dec2 := NewDecoder(bytes.NewReader(script), WithProfile(ProfileCanonical), WithMaxBuffer(ClientResponseSize))
	msgs, err := dec2.DecodeAll()
	if err != nil {
		t.Fatalf("cap=176 should decode all frames: %v", err)
	}
	if len(msgs) != 7 {
		t.Fatalf("decoded %d messages", len(msgs))
	}
	if dec2.Buffered() != 0 {
		t.Fatalf("cache not drained: %d bytes", dec2.Buffered())
	}

	// Default cap is exactly 4 MiB and is configurable.
	d := NewDecoder(bytes.NewReader(script))
	if d.MaxBuffer() != DefaultMaxBuffer || DefaultMaxBuffer != 4<<20 {
		t.Fatalf("default cap = %d constant=%d", d.MaxBuffer(), DefaultMaxBuffer)
	}
	d2 := NewDecoder(bytes.NewReader(script), WithMaxBuffer(1024))
	if d2.MaxBuffer() != 1024 {
		t.Fatalf("custom cap not applied: %d", d2.MaxBuffer())
	}
}

func TestTruncatedFramesReportedAtBoundary(t *testing.T) {
	// A ClientResponse cut inside the Token region must be ErrTruncated with
	// offset 0 in the canonical grammar (first frame is greeting though; use
	// ProfileClient where ClientResponse is first).
	frames := mustCanonicalMessages(t)
	cr := frames[1]
	cut := cr[:12+4+80+10] // inside Token
	dec := NewDecoder(bytes.NewReader(cut), WithProfile(ProfileClient))
	_, err := dec.Decode()
	var pe *ProtocolError
	if !errors.As(err, &pe) || !errors.Is(err, ErrTruncated) {
		t.Fatalf("want ErrTruncated, got %v", err)
	}
	if pe.Offset != 0 || pe.Type != KindClientResponse {
		t.Fatalf("truncation boundary wrong: %+v", pe)
	}

	// Request cut inside Start-Time, preceded by a valid ClientResponse.
	req := frames[3]
	stream := append(append([]byte{}, frames[1]...), req[:28+3]...)
	dec2 := NewDecoder(bytes.NewReader(stream), WithProfile(ProfileClient))
	if _, err := dec2.Decode(); err != nil {
		t.Fatalf("client response: %v", err)
	}
	_, err = dec2.Decode()
	if !errors.Is(err, ErrTruncated) {
		t.Fatalf("request truncation want ErrTruncated, got %v", err)
	}
}

func TestDecoderRejectsNilReaderGracefully(t *testing.T) {
	defer func() {
		if r := recover(); r != nil {
			t.Fatalf("Decode panicked on nil reader: %v", r)
		}
	}()
	d := NewDecoder(nil)
	_, _ = d.Decode() // nil reader returns an error from Read (nil pointer would panic? io.Reader nil interface call panics)
}
