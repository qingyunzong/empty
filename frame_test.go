package openvpnframe_test

import (
	"bytes"
	"errors"
	"hash"
	"testing"

	ovf "prescreen.local/ps-2bdb1f7495"
)

// ackCountOffset is the on-wire offset of the ACK count byte (package
// internal offsetAckCount = 13), duplicated here because the test lives in
// the external package.
const ackCountOffset = 13

func testSID(fill byte) ovf.SessionID {
	var sid ovf.SessionID
	for i := range sid {
		sid[i] = fill + byte(i)
	}
	return sid
}

func testPeerSID(fill byte) ovf.PeerSessionID {
	var sid ovf.PeerSessionID
	for i := range sid {
		sid[i] = fill + byte(i)
	}
	return sid
}

func mustEncode(t *testing.T, spec ovf.ControlSpec) []byte {
	t.Helper()
	frame, err := ovf.EncodeControl(spec)
	if err != nil {
		t.Fatalf("EncodeControl(%s): unexpected error: %v", spec.Opcode, err)
	}
	return frame
}

func equalU32(a, b []uint32) bool {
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

// TestFirstByteLayout verifies the 5-bit opcode / 3-bit key-id packing for
// every opcode and key id, including canonical wire values.
func TestFirstByteLayout(t *testing.T) {
	for op := ovf.Opcode(1); op <= ovf.Opcode(10); op++ {
		if !op.Known() {
			t.Errorf("opcode %d should be known", op)
		}
		if op.Class() == ovf.ClassUnknown {
			t.Errorf("opcode %d should have a known class", op)
		}
		for key := uint8(0); key < 8; key++ {
			wire := ovf.FirstByte(op, key)
			gotOp, gotKey := ovf.ParseFirstByte(wire)
			if gotOp != op || gotKey != key {
				t.Fatalf("round trip mismatch for op=%d key=%d: got op=%d key=%d (byte=%#02x)",
					op, key, gotOp, gotKey, wire)
			}
			if want := byte(uint8(op)<<ovf.OpcodeShift) | key; wire != want {
				t.Fatalf("op=%d key=%d: wire=%#02x want %#02x", op, key, wire, want)
			}
		}
	}

	if got := ovf.FirstByte(ovf.OpcodeHardResetClientV2, 0); got != 0x38 {
		t.Errorf("client hard reset v2 first byte = %#02x, want 0x38", got)
	}
	if got := ovf.FirstByte(ovf.OpcodeDataV2, 3); got != 0x4B {
		t.Errorf("P_DATA_V2 key 3 first byte = %#02x, want 0x4b", got)
	}
	if ovf.Opcode(15).Known() || ovf.Opcode(15).Class() != ovf.ClassUnknown {
		t.Fatal("opcode 15 must be unknown")
	}
}

// TestParseHeaderControlRoundTrip encodes realistic control frames and parses
// every field back, including the maximum 255-entry ACK array.
func TestParseHeaderControlRoundTrip(t *testing.T) {
	local := testSID(0x10)
	remote := testSID(0xa0)

	cases := []struct {
		name   string
		op     ovf.Opcode
		key    uint8
		seq    uint32
		acks   []uint32
		msg    []byte
		remote ovf.SessionID
	}{
		{name: "no-ack", op: ovf.OpcodeControlV1, key: 0, seq: 1, acks: nil, msg: []byte("tls"), remote: remote},
		{name: "three-acks", op: ovf.OpcodeAckV1, key: 2, seq: 42, acks: []uint32{10, 20, 30}, msg: nil, remote: remote},
		{name: "client-reset-zero-remote", op: ovf.OpcodeHardResetClientV2, key: 0, seq: 1, acks: nil, msg: nil, remote: ovf.SessionID{}},
		{name: "max-ack-array", op: ovf.OpcodeHardResetServerV2, key: 7, seq: 0xffffffff, acks: make([]uint32, ovf.MaxAckCount), msg: []byte("x"), remote: remote},
	}

	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			for i := range tc.acks {
				tc.acks[i] = uint32(i+1)*7 + 1
			}
			frame := mustEncode(t, ovf.ControlSpec{
				Opcode: tc.op, KeyID: tc.key, LocalSession: local, Sequence: tc.seq,
				ACKs: tc.acks, RemoteSession: tc.remote, Message: tc.msg,
			})

			header, err := ovf.ParseHeader(frame)
			if err != nil {
				t.Fatalf("ParseHeader: %v", err)
			}
			if header.Opcode != tc.op || header.KeyID != tc.key {
				t.Errorf("first byte mismatch: op=%s key=%d", header.Opcode, header.KeyID)
			}
			if header.LocalSession != local {
				t.Errorf("local session = %s want %s", header.LocalSession, local)
			}
			if header.RemoteSession != tc.remote {
				t.Errorf("remote session = %s want %s", header.RemoteSession, tc.remote)
			}
			if header.Sequence != tc.seq {
				t.Errorf("sequence = %d want %d", header.Sequence, tc.seq)
			}
			if header.AckCount != len(tc.acks) {
				t.Fatalf("AckCount = %d want %d", header.AckCount, len(tc.acks))
			}
			wantEnd := ovf.MinControlHeaderLen + 4*len(tc.acks)
			if header.HeaderEnd != wantEnd {
				t.Errorf("HeaderEnd = %d want %d", header.HeaderEnd, wantEnd)
			}
			if len(header.AckRaw) != 4*len(tc.acks) {
				t.Fatalf("AckRaw len = %d want %d", len(header.AckRaw), 4*len(tc.acks))
			}
			if got := header.AckIDs(nil); !equalU32(got, tc.acks) {
				t.Errorf("decoded ACKs mismatch:\n got %v\nwant %v", got, tc.acks)
			}
			for i, wantID := range tc.acks {
				if got := header.AckID(i); got != wantID {
					t.Errorf("AckID(%d) = %d want %d", i, got, wantID)
				}
			}
			if got := frame[header.HeaderEnd:]; !bytes.Equal(got, tc.msg) {
				t.Errorf("payload = %x want %x", got, tc.msg)
			}
		})
	}
}

// TestParseHeaderMalformed exercises every truncation/overrun boundary. None
// of these inputs may panic, and each must map to the precise sentinel.
func TestParseHeaderMalformed(t *testing.T) {
	withCount := func(n int, total int) []byte {
		buf := make([]byte, total)
		buf[0] = ovf.FirstByte(ovf.OpcodeControlV1, 0)
		if total > ackCountOffset {
			buf[ackCountOffset] = byte(n)
		}
		return buf
	}

	fiveAckFrame := mustEncode(t, ovf.ControlSpec{
		Opcode: ovf.OpcodeAckV1, LocalSession: testSID(1), Sequence: 7,
		ACKs: []uint32{1, 2, 3, 4, 5}, RemoteSession: testSID(2),
	})

	tests := []struct {
		name string
		buf  []byte
		want error
	}{
		{name: "empty", buf: []byte{}, want: ovf.ErrShortFirstByte},
		{name: "only-first-byte", buf: []byte{0x38}, want: ovf.ErrShortLocalSession},
		{name: "local-session-truncated", buf: withCount(0, 8), want: ovf.ErrShortLocalSession},
		{name: "sequence-truncated", buf: withCount(0, 12), want: ovf.ErrShortSequence},
		{name: "ack-count-missing", buf: withCount(0, 13), want: ovf.ErrShortAckCount},
		{name: "ack-count-overrun-small", buf: withCount(10, 19), want: ovf.ErrShortAckArray},
		{name: "ack-count-255-overrun", buf: withCount(255, 64), want: ovf.ErrShortAckArray},
		{name: "ack-array-ends-exactly-no-remote", buf: withCount(2, 22), want: ovf.ErrShortRemoteSession},
		{name: "nonzero-ack-missing-remote-sid", buf: fiveAckFrame[:len(fiveAckFrame)-5], want: ovf.ErrShortRemoteSession},
		{name: "zero-ack-missing-remote-sid", buf: mustEncode(t, ovf.ControlSpec{
			Opcode: ovf.OpcodeControlV1, LocalSession: testSID(1), Sequence: 1,
			RemoteSession: testSID(2),
		})[:ovf.MinControlHeaderLen-2], want: ovf.ErrShortRemoteSession},
		{name: "data-v2-opcode-in-control-parser", buf: []byte{ovf.FirstByte(ovf.OpcodeDataV2, 0), 1, 2, 3, 4}, want: ovf.ErrOpcodeClass},
		{name: "unknown-opcode-in-control-parser", buf: []byte{0x78, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, want: ovf.ErrOpcodeClass},
	}

	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			header, err := ovf.ParseHeader(tc.buf)
			if err == nil {
				t.Fatalf("ParseHeader accepted malformed frame: %+v", header)
			}
			if !errors.Is(err, tc.want) {
				t.Fatalf("error = %v, want errors.Is %v", err, tc.want)
			}
			var pe *ovf.ParseError
			if !errors.As(err, &pe) {
				t.Fatalf("error %v is not *ParseError", err)
			}
			if pe.Code == nil {
				t.Fatal("ParseError.Code is nil")
			}
		})
	}
}

// TestParseErrorBoundaryContext checks the offset/need/have annotation on the
// headline ACK overrun.
func TestParseErrorBoundaryContext(t *testing.T) {
	buf := make([]byte, 64)
	buf[0] = ovf.FirstByte(ovf.OpcodeControlV1, 0)
	buf[13] = 255
	_, err := ovf.ParseHeader(buf)
	var pe *ovf.ParseError
	if !errors.As(err, &pe) {
		t.Fatalf("expected *ParseError, got %T: %v", err, err)
	}
	if !errors.Is(err, ovf.ErrShortAckArray) {
		t.Fatalf("unexpected sentinel: %v", err)
	}
	if pe.Need != 255*4 || pe.Have != 64-14 {
		t.Errorf("boundary context need=%d have=%d, want need=%d have=%d",
			pe.Need, pe.Have, 255*4, 64-14)
	}
}

// TestZeroRemoteSessionAccepted proves a zero remote session (initial client
// hard reset) is a legal value and is not conflated with a missing field.
func TestZeroRemoteSessionAccepted(t *testing.T) {
	frame := mustEncode(t, ovf.ControlSpec{
		Opcode: ovf.OpcodeHardResetClientV2, LocalSession: testSID(0x42),
		Sequence: 1, RemoteSession: ovf.SessionID{},
	})
	header, err := ovf.ParseHeader(frame)
	if err != nil {
		t.Fatalf("ParseHeader with zero remote session: %v", err)
	}
	if !header.RemoteSession.IsZero() {
		t.Fatal("remote session should be zero")
	}
	decoded, err := ovf.Decode(frame)
	if err != nil {
		t.Fatalf("Decode: %v", err)
	}
	if decoded.Kind != ovf.KindControl || decoded.RemoteSession != (ovf.SessionID{}) {
		t.Fatalf("unexpected decoded frame: kind=%v remote=%s", decoded.Kind, decoded.RemoteSession)
	}
}

// TestDecodeAuthTailBoundary verifies fixed-length HMAC tail reservation and
// truncation rejection.
func TestDecodeAuthTailBoundary(t *testing.T) {
	base := mustEncode(t, ovf.ControlSpec{
		Opcode: ovf.OpcodeAckV1, LocalSession: testSID(1), Sequence: 9,
		ACKs: []uint32{1, 2}, RemoteSession: testSID(2),
	})

	plain, err := ovf.Decode(base)
	if err != nil {
		t.Fatalf("Decode without auth policy: %v", err)
	}
	if plain.AuthLen != 0 || plain.AuthTail != nil || len(plain.Payload) != 0 {
		t.Fatalf("unexpected plain frame auth/payload state: authLen=%d tail=%v payload=%x",
			plain.AuthLen, plain.AuthTail, plain.Payload)
	}

	tailed := append(append([]byte{}, base...), make([]byte, ovf.AuthLenSHA1)...)
	f, err := ovf.Decode(tailed, ovf.WithAuthTail(ovf.AuthLenSHA1))
	if err != nil {
		t.Fatalf("Decode with full auth tail: %v", err)
	}
	if f.AuthLen != ovf.AuthLenSHA1 || len(f.AuthTail) != ovf.AuthLenSHA1 {
		t.Fatalf("auth tail not reserved correctly: len=%d", len(f.AuthTail))
	}
	if len(f.Payload) != 0 {
		t.Fatalf("ACK-only frame should have empty payload, got %x", f.Payload)
	}

	truncated := tailed[:len(tailed)-1]
	_, err = ovf.Decode(truncated, ovf.WithAuthTail(ovf.AuthLenSHA1))
	if !errors.Is(err, ovf.ErrTruncatedAuthTail) {
		t.Fatalf("truncated tail error = %v, want ErrTruncatedAuthTail", err)
	}

	_, err = ovf.Decode(base, ovf.WithAuthTail(ovf.AuthLenSHA256))
	if !errors.Is(err, ovf.ErrTruncatedAuthTail) {
		t.Fatalf("missing tail error = %v, want ErrTruncatedAuthTail", err)
	}

	if _, err := ovf.Decode(tailed, ovf.WithAuthTail(-1)); !errors.Is(err, ovf.ErrInvalidAuthLength) {
		t.Fatalf("negative auth length error = %v, want ErrInvalidAuthLength", err)
	}
}

// TestHMACAuthTailVerification exercises real HMAC-SHA1/SHA256 tail
// verification and tamper detection.
func TestHMACAuthTailVerification(t *testing.T) {
	key := []byte("openvpnframe-tls-auth-key-0123456789")
	for _, tc := range []struct {
		name    string
		tailLen int
		newHash func() hash.Hash
	}{
		{name: "sha1", tailLen: ovf.AuthLenSHA1, newHash: ovf.SHA1New},
		{name: "sha256", tailLen: ovf.AuthLenSHA256, newHash: ovf.SHA256New},
	} {
		t.Run(tc.name, func(t *testing.T) {
			base := mustEncode(t, ovf.ControlSpec{
				Opcode: ovf.OpcodeControlV1, LocalSession: testSID(3), Sequence: 5,
				RemoteSession: testSID(4), Message: []byte("control-message"),
			})
			tag := ovf.ComputeHMAC(key, base, tc.newHash)
			if len(tag) != tc.tailLen {
				t.Fatalf("tag length = %d want %d", len(tag), tc.tailLen)
			}
			frame := append(append([]byte{}, base...), tag...)

			f, err := ovf.Decode(frame, ovf.WithAuthTail(tc.tailLen))
			if err != nil {
				t.Fatalf("Decode signed frame: %v", err)
			}
			if !f.VerifyAuthTail(key, tc.newHash) {
				t.Fatal("valid HMAC tail failed verification")
			}
			if !ovf.VerifyHMAC(key, f.SignedPrefix(), f.AuthTail, tc.newHash) {
				t.Fatal("VerifyHMAC helper rejected valid tag")
			}

			tampered := append([]byte{}, frame...)
			tampered[len(tampered)-1] ^= 0xff
			bad, err := ovf.Decode(tampered, ovf.WithAuthTail(tc.tailLen))
			if err != nil {
				t.Fatalf("Decode tampered frame should still be structurally parseable: %v", err)
			}
			if bad.VerifyAuthTail(key, tc.newHash) {
				t.Fatal("tampered HMAC tail verified")
			}
		})
	}
}

// TestDataFrames covers P_DATA_V1/V2 opcode layout and the 4-byte peer
// session boundary.
func TestDataFrames(t *testing.T) {
	peer := testPeerSID(0x50)
	frame := ovf.EncodeDataV2(3, peer, []byte("encrypted-payload"), nil)
	f, err := ovf.Decode(frame)
	if err != nil {
		t.Fatalf("Decode P_DATA_V2: %v", err)
	}
	if f.Kind != ovf.KindDataV2 || f.KeyID != 3 || f.Peer != peer {
		t.Fatalf("P_DATA_V2 fields wrong: kind=%v key=%d peer=%s", f.Kind, f.KeyID, f.Peer)
	}
	if f.HeaderEnd != 5 || !bytes.Equal(f.Payload, []byte("encrypted-payload")) {
		t.Fatalf("P_DATA_V2 boundary/payload wrong: end=%d payload=%x", f.HeaderEnd, f.Payload)
	}

	if _, err := ovf.Decode(frame[:3]); !errors.Is(err, ovf.ErrShortPeerSession) {
		t.Fatalf("truncated P_DATA_V2 error = %v, want ErrShortPeerSession", err)
	}

	v1 := []byte{ovf.FirstByte(ovf.OpcodeDataV1, 0), 0xde, 0xad, 0xbe, 0xef}
	f1, err := ovf.Decode(v1)
	if err != nil {
		t.Fatalf("Decode P_DATA_V1: %v", err)
	}
	if f1.Kind != ovf.KindDataV1 || f1.HeaderEnd != 1 || !bytes.Equal(f1.Payload, v1[1:]) {
		t.Fatalf("P_DATA_V1 fields wrong: %+v", f1)
	}

	unknown := []byte{0x78, 1, 2, 3}
	if _, err := ovf.Decode(unknown); !errors.Is(err, ovf.ErrUnknownOpcode) {
		t.Fatalf("strict unknown opcode error = %v", err)
	}
	fu, err := ovf.Decode(unknown, ovf.WithPermissiveOpcode())
	if err != nil {
		t.Fatalf("permissive Decode: %v", err)
	}
	if fu.Kind != ovf.KindUnknown || fu.HeaderEnd != 1 || !bytes.Equal(fu.Payload, unknown[1:]) {
		t.Fatalf("permissive unknown frame wrong: %+v", fu)
	}

	if _, err := ovf.Decode(nil); !errors.Is(err, ovf.ErrEmptyFrame) {
		t.Fatalf("empty Decode error = %v, want ErrEmptyFrame", err)
	}
}

// TestEncodeControlValidation checks encoder-side guards.
func TestEncodeControlValidation(t *testing.T) {
	if _, err := ovf.EncodeControl(ovf.ControlSpec{ACKs: make([]uint32, 256)}); !errors.Is(err, ovf.ErrAckCountTooLarge) {
		t.Fatalf("256 ACKs error = %v, want ErrAckCountTooLarge", err)
	}
	if _, err := ovf.EncodeControl(ovf.ControlSpec{Opcode: ovf.OpcodeDataV2}); !errors.Is(err, ovf.ErrOpcodeClass) {
		t.Fatalf("data opcode encode error = %v, want ErrOpcodeClass", err)
	}
	if _, err := ovf.EncodeControl(ovf.ControlSpec{AuthLen: 4, AuthTail: []byte{1, 2, 3}}); !errors.Is(err, ovf.ErrAuthLengthMismatch) {
		t.Fatalf("auth mismatch error = %v, want ErrAuthLengthMismatch", err)
	}

	// Explicit tail is copied verbatim and round-trips.
	tail := bytes.Repeat([]byte{0xAB}, ovf.AuthLenSHA256)
	frame := mustEncode(t, ovf.ControlSpec{
		Opcode: ovf.OpcodeAckV1, LocalSession: testSID(9), Sequence: 1,
		ACKs: []uint32{1, 2}, RemoteSession: testSID(8), AuthTail: tail,
	})
	f, err := ovf.Decode(frame, ovf.WithAuthTail(ovf.AuthLenSHA256))
	if err != nil {
		t.Fatalf("Decode: %v", err)
	}
	if !bytes.Equal(f.AuthTail, tail) {
		t.Fatal("explicit auth tail not preserved")
	}
}

// TestDecodeIntoReuse verifies that DecodeInto fully resets a reused Frame
// between packets with different policies and shapes.
func TestDecodeIntoReuse(t *testing.T) {
	var reused ovf.Frame

	tailed := mustEncode(t, ovf.ControlSpec{
		Opcode: ovf.OpcodeAckV1, LocalSession: testSID(1), Sequence: 1,
		ACKs: []uint32{1, 2}, RemoteSession: testSID(2),
	})
	tailed = append(tailed, make([]byte, ovf.AuthLenSHA1)...)
	if err := ovf.DecodeInto(tailed, &reused, ovf.WithAuthTail(ovf.AuthLenSHA1)); err != nil {
		t.Fatalf("first DecodeInto: %v", err)
	}
	if reused.AuthLen != ovf.AuthLenSHA1 || len(reused.AuthTail) != ovf.AuthLenSHA1 {
		t.Fatal("first decode auth state wrong")
	}

	plain := mustEncode(t, ovf.ControlSpec{
		Opcode: ovf.OpcodeControlV1, LocalSession: testSID(3), Sequence: 2,
		RemoteSession: testSID(4), Message: []byte("next"),
	})
	if err := ovf.DecodeInto(plain, &reused); err != nil {
		t.Fatalf("second DecodeInto: %v", err)
	}
	if reused.AuthLen != 0 || reused.AuthTail != nil {
		t.Fatalf("stale auth state after reuse: authLen=%d tail=%v", reused.AuthLen, reused.AuthTail)
	}
	if reused.Sequence != 2 || reused.AckCount != 0 || !bytes.Equal(reused.Payload, []byte("next")) {
		t.Fatalf("second decode fields wrong: seq=%d acks=%d payload=%x",
			reused.Sequence, reused.AckCount, reused.Payload)
	}

	if err := ovf.DecodeInto(nil, &reused); !errors.Is(err, ovf.ErrEmptyFrame) {
		t.Fatalf("DecodeInto(nil) error = %v want ErrEmptyFrame", err)
	}
}
