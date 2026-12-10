package twamp

import (
	"bytes"
	"encoding/binary"
	"errors"
	"testing"
	"time"
)

func patternBytes(n int, base byte) []byte {
	b := make([]byte, n)
	for i := range b {
		b[i] = base + byte(i*7+1)
	}
	return b
}

func TestMessageSizes(t *testing.T) {
	cases := []struct {
		msg  Message
		want int
		kind Kind
	}{
		{&ServerGreeting{}, ServerGreetingSize, KindServerGreeting},
		{&ClientResponse{}, ClientResponseSize, KindClientResponse},
		{&ServerStart{}, ServerStartSize, KindServerStart},
		{&RequestSession{}, RequestSessionSize, KindRequestSession},
		{&AcceptSession{}, AcceptSessionSize, KindAcceptSession},
		{&SessionControl{Command: CommandStartSessions}, StartSessionsSize, KindStartSessions},
		{&SessionControl{Command: CommandStopSessions}, StopSessionsSize, KindStopSessions},
	}
	for _, tc := range cases {
		if got := tc.msg.Size(); got != tc.want {
			t.Errorf("%T Size() = %d, want %d", tc.msg, got, tc.want)
		}
		if tc.msg.Kind() != tc.kind {
			t.Errorf("%T Kind() = %v, want %v", tc.msg, tc.msg.Kind(), tc.kind)
		}
		b, err := tc.msg.MarshalBinary()
		if err != nil {
			t.Fatalf("MarshalBinary %T: %v", tc.msg, err)
		}
		if len(b) != tc.want {
			t.Fatalf("%T marshaled %d bytes, want %d", tc.msg, len(b), tc.want)
		}
	}
}

func TestServerGreetingGoldenLayout(t *testing.T) {
	g, err := NewServerGreeting(ModeUnauthenticated|ModeAuthenticated,
		bytes.Repeat([]byte{0x11}, 16), bytes.Repeat([]byte{0x22}, 16), 1000)
	if err != nil {
		t.Fatal(err)
	}
	b := g.MustEncode(t)
	if len(b) != 56 {
		t.Fatalf("len = %d", len(b))
	}
	if !allZero(b[0:12]) {
		t.Errorf("leading Unused not zero: % x", b[0:12])
	}
	if got := binary.BigEndian.Uint32(b[12:16]); got != uint32(ModeUnauthenticated|ModeAuthenticated) {
		t.Errorf("mode wire = 0x%08x", got)
	}
	if b[16] != 0x11 || b[31] != 0x11 {
		t.Errorf("challenge region wrong: % x", b[16:32])
	}
	if b[32] != 0x22 || b[47] != 0x22 {
		t.Errorf("salt region wrong: % x", b[32:48])
	}
	if got := binary.BigEndian.Uint32(b[48:52]); got != 1000 {
		t.Errorf("count = %d", got)
	}
	if !allZero(b[52:56]) {
		t.Errorf("trailing MBZ not zero: % x", b[52:56])
	}
	parsed, err := ParseServerGreeting(b)
	if err != nil {
		t.Fatalf("ParseServerGreeting: %v", err)
	}
	if parsed.Mode != g.Mode || parsed.Count != g.Count ||
		!bytes.Equal(parsed.Challenge[:], g.Challenge[:]) ||
		!bytes.Equal(parsed.Salt[:], g.Salt[:]) {
		t.Errorf("round-trip mismatch: %+v vs %+v", parsed, g)
	}
}

func TestClientResponseGoldenLayout(t *testing.T) {
	c, err := NewClientResponse(ModeAuthenticated, []byte("node-7"),
		patternBytes(64, 0x30), patternBytes(16, 0x40))
	if err != nil {
		t.Fatal(err)
	}
	if err := c.SetKeyID("node-7"); err != nil {
		t.Fatal(err)
	}
	b := c.MustEncode(t)
	if len(b) != 176 {
		t.Fatalf("len = %d", len(b))
	}
	if !allZero(b[0:12]) {
		t.Errorf("Unused not zero")
	}
	if got := binary.BigEndian.Uint32(b[12:16]); got != uint32(ModeAuthenticated) {
		t.Errorf("mode = 0x%08x want 0x00000002", got)
	}
	if string(b[16:22]) != "node-7" {
		t.Errorf("KeyID at offset 16 = %q", b[16:96])
	}
	if b[22] != 0 || b[95] != 0 {
		t.Errorf("KeyID not zero padded: b[22]=%d b[95]=%d", b[22], b[95])
	}
	if b[96] != patternBytes(64, 0x30)[0] || b[159] != patternBytes(64, 0x30)[63] {
		t.Errorf("Token region mismatch")
	}
	if b[160] != patternBytes(16, 0x40)[0] || b[175] != patternBytes(16, 0x40)[15] {
		t.Errorf("ClientIV region mismatch")
	}
	parsed, err := ParseClientResponse(b)
	if err != nil {
		t.Fatalf("ParseClientResponse: %v", err)
	}
	if parsed.KeyIDString() != "node-7" {
		t.Errorf("KeyIDString = %q", parsed.KeyIDString())
	}
	if !bytes.Equal(parsed.Token[:], c.Token[:]) || !bytes.Equal(parsed.ClientIV[:], c.ClientIV[:]) {
		t.Errorf("crypto material round-trip mismatch")
	}
}

func TestServerStartLayoutAndCodes(t *testing.T) {
	ts := NewTimestamp(time.Date(2026, 12, 10, 1, 2, 3, 0, time.UTC))
	s, err := NewServerStart(AcceptOK, bytes.Repeat([]byte{0x50}, 16), ts)
	if err != nil {
		t.Fatal(err)
	}
	b := s.MustEncode(t)
	if len(b) != 48 {
		t.Fatalf("len=%d", len(b))
	}
	if !allZero(b[0:15]) {
		t.Errorf("MBZ prefix non-zero")
	}
	if b[15] != 0 {
		t.Errorf("Accept at offset 15 = %d", b[15])
	}
	if b[16] != 0x50 {
		t.Errorf("ServerIV offset wrong")
	}
	if b[31] != 0x50 {
		t.Errorf("ServerIV last byte wrong")
	}
	if got := DecodeTimestamp(b[32:40]); got != ts {
		t.Errorf("StartTime = %+v want %+v", got, ts)
	}
	if !allZero(b[40:48]) {
		t.Errorf("MBZ suffix non-zero")
	}
	p, err := ParseServerStart(b)
	if err != nil {
		t.Fatal(err)
	}
	if p.Accept != AcceptOK || p.StartTime != ts {
		t.Errorf("round-trip mismatch %+v", p)
	}

	// Defined rejection codes decode successfully (they are legal protocol
	// responses), but abnormal codes are rejected.
	for _, code := range []AcceptCode{AcceptFailure, AcceptInternalError, AcceptNotSupported,
		AcceptPermanentResourceLimitation, AcceptTemporaryResourceLimitation} {
		raw := make([]byte, ServerStartSize)
		raw[15] = byte(code)
		if _, err := ParseServerStart(raw); err != nil {
			t.Errorf("defined accept code %d rejected: %v", code, err)
		}
	}
	for _, code := range []AcceptCode{6, 7, 99, 255} {
		raw := make([]byte, ServerStartSize)
		raw[15] = byte(code)
		_, err := ParseServerStart(raw)
		if !errors.Is(err, ErrAccept) {
			t.Errorf("code %d: want ErrAccept, got %v", code, err)
		}
	}
}

func TestRequestSessionGoldenLayout(t *testing.T) {
	start := NewTimestamp(time.Unix(1700000000, 123456789).UTC())
	timeout := Timestamp{Seconds: 10, Fraction: 0}
	sender := make([]byte, 16)
	copy(sender, netIPv4(10, 0, 0, 1))
	receiver := make([]byte, 16)
	copy(receiver, netIPv4(192, 168, 1, 254))
	r, err := NewRequestSession(IPVersion4, 40000, 862, sender, receiver, start, timeout)
	if err != nil {
		t.Fatal(err)
	}
	r.TypeP = 0x00000028 // AF11 DSCP
	copy(r.HMAC[:], patternBytes(16, 0x60))
	b := r.MustEncode(t)
	if len(b) != RequestSessionSize {
		t.Fatalf("len=%d", len(b))
	}
	if b[0] != CommandRequestTWSession || b[1] != 0 || b[2] != 4 || b[3] != 0 {
		t.Errorf("command word wrong: % x", b[0:4])
	}
	if got := binary.BigEndian.Uint32(b[4:8]); got != 0x28 {
		t.Errorf("TypeP = 0x%x", got)
	}
	if !allZero(b[8:24]) {
		t.Errorf("request SID must be zero")
	}
	if got := binary.BigEndian.Uint32(b[24:28]); got != 0 {
		t.Errorf("PaddingLength = %d", got)
	}
	if DecodeTimestamp(b[28:36]) != start {
		t.Errorf("StartTime mismatch")
	}
	if DecodeTimestamp(b[36:44]) != timeout {
		t.Errorf("Timeout mismatch")
	}
	if binary.BigEndian.Uint32(b[44:48]) != 0 || binary.BigEndian.Uint32(b[48:52]) != 0 {
		t.Errorf("slot/packet counts must be zero")
	}
	if binary.BigEndian.Uint16(b[52:54]) != 40000 || binary.BigEndian.Uint16(b[54:56]) != 862 {
		t.Errorf("ports wrong: %d %d", binary.BigEndian.Uint16(b[52:54]), binary.BigEndian.Uint16(b[54:56]))
	}
	if !bytes.Equal(b[56:60], netIPv4(10, 0, 0, 1)) || !allZero(b[60:72]) {
		t.Errorf("sender address block wrong: % x", b[56:72])
	}
	if !bytes.Equal(b[72:76], netIPv4(192, 168, 1, 254)) || !allZero(b[76:88]) {
		t.Errorf("receiver address block wrong: % x", b[72:88])
	}
	if !allZero(b[88:96]) {
		t.Errorf("reserved tail non-zero")
	}
	if b[96] != patternBytes(16, 0x60)[0] || b[111] != patternBytes(16, 0x60)[15] {
		t.Errorf("HMAC region wrong")
	}
	p, err := ParseRequestSession(b)
	if err != nil {
		t.Fatalf("ParseRequestSession: %v", err)
	}
	if p.SenderPort != 40000 || p.ReceiverPort != 862 || p.TypeP != 0x28 ||
		p.StartTime != start || p.Timeout != timeout ||
		!bytes.Equal(p.SenderAddress[:], sender) || !bytes.Equal(p.HMAC[:], r.HMAC[:]) {
		t.Errorf("request round-trip mismatch: %+v", p)
	}
}

func TestAcceptSessionAndControlsRoundTrip(t *testing.T) {
	sid := patternBytes(16, 0x70)
	hmac := patternBytes(16, 0x80)
	a, err := NewAcceptSession(AcceptOK, 40001, sid, hmac)
	if err != nil {
		t.Fatal(err)
	}
	b := a.MustEncode(t)
	if b[0] != 0 || b[1] != 0 || binary.BigEndian.Uint16(b[2:4]) != 40001 {
		t.Errorf("accept header wrong: % x", b[0:4])
	}
	if !bytes.Equal(b[4:20], sid) || !allZero(b[20:32]) || !bytes.Equal(b[32:48], hmac) {
		t.Errorf("accept regions wrong")
	}
	pa, err := ParseAcceptSession(b)
	if err != nil {
		t.Fatal(err)
	}
	if pa.Kind() != KindAcceptSession || pa.Port != 40001 || !bytes.Equal(pa.SID[:], sid) {
		t.Errorf("accept round-trip mismatch %+v", pa)
	}

	start, err := NewStartSessions(7, hmac)
	if err != nil {
		t.Fatal(err)
	}
	sb := start.MustEncode(t)
	if sb[0] != CommandStartSessions || !allZero(sb[1:4]) ||
		binary.BigEndian.Uint32(sb[4:8]) != 7 || !allZero(sb[8:16]) ||
		!bytes.Equal(sb[16:32], hmac) {
		t.Errorf("start layout wrong: % x", sb)
	}
	ps, err := ParseSessionControl(sb)
	if err != nil || ps.Kind() != KindStartSessions || ps.NumberOfSessions != 7 {
		t.Fatalf("start parse: %+v err=%v", ps, err)
	}

	stop, err := NewStopSessions(7, hmac)
	if err != nil {
		t.Fatal(err)
	}
	tb := stop.MustEncode(t)
	if tb[0] != CommandStopSessions {
		t.Errorf("stop command byte = %d", tb[0])
	}
	pst, err := ParseSessionControl(tb)
	if err != nil || pst.Kind() != KindStopSessions {
		t.Fatalf("stop parse: %+v err=%v", pst, err)
	}
}

func TestModeValidationTable(t *testing.T) {
	greetingValid := []Mode{0x00000001, 0x00000002, 0x00000004, 0x00000003, 0x00000005, 0x00000006, 0x00000007}
	for _, m := range greetingValid {
		if !m.ValidGreeting() {
			t.Errorf("greeting mode 0x%08x should be valid", m)
		}
	}
	greetingInvalid := []Mode{0, 0x00000008, 0x00000010, 0x80000000, 0x0000000F, 0xFFFFFFFF}
	for _, m := range greetingInvalid {
		if m.ValidGreeting() {
			t.Errorf("greeting mode 0x%08x should be invalid", m)
		}
	}
	selectionValid := []Mode{ModeUnauthenticated, ModeAuthenticated, ModeEncrypted}
	for _, m := range selectionValid {
		if !m.ValidSelection() {
			t.Errorf("selection mode 0x%x valid", m)
		}
	}
	selectionInvalid := []Mode{0, ModeUnauthenticated | ModeAuthenticated, ModeAuthenticated | ModeEncrypted,
		ModeCoreMask, 0x00000008, 0xFFFFFFFF}
	for _, m := range selectionInvalid {
		if m.ValidSelection() {
			t.Errorf("client selection 0x%08x should be invalid", m)
		}
	}
}

func TestParseRejectsLengthAndReserved(t *testing.T) {
	good := mustCanonicalMessages(t)
	cases := []struct {
		name  string
		parse func([]byte) error
		frame []byte
		want  error
	}{
		{"greeting short", func(b []byte) error { _, e := ParseServerGreeting(b); return e }, good[0][:55], ErrLength},
		{"greeting long", func(b []byte) error { _, e := ParseServerGreeting(append(append([]byte{}, good[0]...), 0)); return e }, append(good[0], 0), ErrLength},
		{"greeting unused nonzero", func(b []byte) error { _, e := ParseServerGreeting(b); return e }, mutate(good[0], 0, 1), ErrReserved},
		{"greeting mode conflict", func(b []byte) error { _, e := ParseServerGreeting(b); return e }, putU32(good[0], 12, 0x00000009), ErrMode},
		{"client short token truncation", func(b []byte) error { _, e := ParseClientResponse(b); return e }, good[1][:150], ErrLength},
		{"client mode multi-bit", func(b []byte) error { _, e := ParseClientResponse(b); return e }, putU32(good[1], 12, 0x00000007), ErrMode},
		{"client unused nonzero", func(b []byte) error { _, e := ParseClientResponse(b); return e }, mutate(good[1], 5, 0x01), ErrReserved},
		{"serverstart bad accept", func(b []byte) error { _, e := ParseServerStart(b); return e }, mutate(good[2], 15, 99), ErrAccept},
		{"serverstart prefix nonzero", func(b []byte) error { _, e := ParseServerStart(b); return e }, mutate(good[2], 7, 0xAA), ErrReserved},
		{"request bad command", func(b []byte) error { _, e := ParseRequestSession(b); return e }, mutate(good[3], 0, 6), ErrCommand},
		{"request conf nonzero", func(b []byte) error { _, e := ParseRequestSession(b); return e }, mutate(good[3], 3, 1), ErrMode},
		{"request slots nonzero", func(b []byte) error { _, e := ParseRequestSession(b); return e }, putU32(good[3], 44, 1), ErrLength},
		{"request ipv4 padding nonzero", func(b []byte) error { _, e := ParseRequestSession(b); return e }, mutate(good[3], 65, 0x01), ErrReserved},
		{"accept bad code", func(b []byte) error { _, e := ParseAcceptSession(b); return e }, mutate(good[4], 0, 200), ErrAccept},
		{"accept mbz nonzero", func(b []byte) error { _, e := ParseAcceptSession(b); return e }, mutate(good[4], 1, 1), ErrReserved},
		{"start reserved nonzero", func(b []byte) error { _, e := ParseSessionControl(b); return e }, mutate(good[5], 2, 0xFF), ErrReserved},
		{"stop command wrong", func(b []byte) error { _, e := ParseSessionControl(b); return e }, mutate(good[6], 0, 9), ErrCommand},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			err := tc.parse(tc.frame)
			if !errors.Is(err, tc.want) {
				t.Fatalf("want errors.Is(%v), got %v", tc.want, err)
			}
			var pe *ProtocolError
			if errors.As(err, &pe) && pe.Kind == nil {
				t.Fatalf("protocol error missing sentinel kind: %v", err)
			}
		})
	}
}

// --- small test helpers ---

func (m *ServerGreeting) MustEncode(t *testing.T) []byte {
	t.Helper()
	b, err := m.MarshalBinary()
	if err != nil {
		t.Fatal(err)
	}
	return b
}

func (c *ClientResponse) MustEncode(t *testing.T) []byte {
	t.Helper()
	b, err := c.MarshalBinary()
	if err != nil {
		t.Fatal(err)
	}
	return b
}

func (s *ServerStart) MustEncode(t *testing.T) []byte {
	t.Helper()
	b, err := s.MarshalBinary()
	if err != nil {
		t.Fatal(err)
	}
	return b
}

func (r *RequestSession) MustEncode(t *testing.T) []byte {
	t.Helper()
	b, err := r.MarshalBinary()
	if err != nil {
		t.Fatal(err)
	}
	return b
}

func (a *AcceptSession) MustEncode(t *testing.T) []byte {
	t.Helper()
	b, err := a.MarshalBinary()
	if err != nil {
		t.Fatal(err)
	}
	return b
}

func (s *SessionControl) MustEncode(t *testing.T) []byte {
	t.Helper()
	b, err := s.MarshalBinary()
	if err != nil {
		t.Fatal(err)
	}
	return b
}

func netIPv4(a, b, c, d byte) []byte { return []byte{a, b, c, d} }

func mutate(b []byte, offset int, v byte) []byte {
	out := append([]byte{}, b...)
	out[offset] = v
	return out
}

func putU32(b []byte, offset int, v uint32) []byte {
	out := append([]byte{}, b...)
	binary.BigEndian.PutUint32(out[offset:offset+4], v)
	return out
}

// mustCanonicalMessages returns the seven encoded frames in canonical order.
func mustCanonicalMessages(t *testing.T) [][]byte {
	t.Helper()
	g, err := NewServerGreeting(ModeUnauthenticated, bytes.Repeat([]byte{0x11}, 16), bytes.Repeat([]byte{0x22}, 16), 1000)
	if err != nil {
		t.Fatal(err)
	}
	c, err := NewClientResponse(ModeUnauthenticated, nil, nil, nil)
	if err != nil {
		t.Fatal(err)
	}
	s, err := NewServerStart(AcceptOK, nil, Timestamp{Seconds: 1700000000, Fraction: 0})
	if err != nil {
		t.Fatal(err)
	}
	r, err := NewRequestSession(IPVersion4, 40000, 862, netIPv4(10, 0, 0, 1), netIPv4(10, 0, 0, 2), Timestamp{Seconds: 1}, Timestamp{Seconds: 10})
	if err != nil {
		t.Fatal(err)
	}
	a, err := NewAcceptSession(AcceptOK, 40001, bytes.Repeat([]byte{0x77}, 16), bytes.Repeat([]byte{0x88}, 16))
	if err != nil {
		t.Fatal(err)
	}
	st, err := NewStartSessions(2, bytes.Repeat([]byte{0x99}, 16))
	if err != nil {
		t.Fatal(err)
	}
	sp, err := NewStopSessions(2, bytes.Repeat([]byte{0x99}, 16))
	if err != nil {
		t.Fatal(err)
	}
	return [][]byte{
		g.MustEncode(t), c.MustEncode(t), s.MustEncode(t), r.MustEncode(t),
		a.MustEncode(t), st.MustEncode(t), sp.MustEncode(t),
	}
}

func canonicalScript(t *testing.T) []byte {
	t.Helper()
	frames := mustCanonicalMessages(t)
	var script []byte
	for _, f := range frames {
		script = append(script, f...)
	}
	return script
}
