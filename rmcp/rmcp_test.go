package rmcp_test

import (
	"bytes"
	"errors"
	"fmt"
	"io"
	"testing"

	"prescreen.local/ps-0ba8249898/rmcp"
)

// asfPingGolden is the mandatory ASF Presence Ping Request:
// RMCP(06 00 FF 06) + ASF EN(00 00 11 BE) + Type(80) + Tag(00) +
// Reserved(00) + DataLength(00 00).
var asfPingGolden = []byte{
	0x06, 0x00, 0xff, 0x06,
	0x00, 0x00, 0x11, 0xbe,
	0x80, 0x00, 0x00, 0x00, 0x00,
}

func mustParse(t *testing.T, data []byte, opts ...rmcp.Option) *rmcp.Packet {
	t.Helper()
	pkt, err := rmcp.Parse(data, opts...)
	if err != nil {
		t.Fatalf("Parse(%x) unexpected error: %v", data, err)
	}
	if pkt == nil {
		t.Fatalf("Parse(%x) returned nil packet without error", data)
	}
	return pkt
}

func wantCode(t *testing.T, err error, want rmcp.ErrorCode) {
	t.Helper()
	if err == nil {
		t.Fatalf("expected validation error code %q, got nil", want)
	}
	var ve *rmcp.ValidationError
	if !errors.As(err, &ve) {
		t.Fatalf("expected *rmcp.ValidationError, got %T: %v", err, err)
	}
	if ve.Code != want {
		t.Fatalf("error code = %q, want %q (err=%v)", ve.Code, want, err)
	}
	if !errors.Is(err, rmcp.ErrMalformed) {
		t.Fatalf("validation error must wrap rmcp.ErrMalformed")
	}
}

func TestClassByteBitLayout(t *testing.T) {
	cases := []struct {
		raw   byte
		ack   bool
		class rmcp.ClassCode
	}{
		{0x06, false, rmcp.ClassASF},
		{0x07, false, rmcp.ClassIPMI},
		{0x08, false, rmcp.ClassOEM},
		{0x87, true, rmcp.ClassIPMI},
		{0x86, true, rmcp.ClassASF},
		{0x00, false, 0},
	}
	for _, tc := range cases {
		ack := tc.raw&rmcp.ClassACKFlag != 0
		class := rmcp.ClassCode(tc.raw & rmcp.ClassCodeMask)
		if ack != tc.ack || class != tc.class {
			t.Errorf("class byte 0x%02x: ack=%v class=%d, want ack=%v class=%d", tc.raw, ack, class, tc.ack, tc.class)
		}
		encoded := (rmcp.RMCPHeader{Version: 0x06, Reserved: 0x00, Sequence: 0xff, ACK: tc.ack, Class: tc.class}).AppendTo(nil)
		if encoded[3] != tc.raw {
			t.Errorf("AppendTo class byte = 0x%02x, want 0x%02x", encoded[3], tc.raw)
		}
	}
	if byte(rmcp.ClassASF) != rmcp.RMCPVersion {
		t.Fatalf("test premise changed: ASF class %d must numerically equal RMCP version %d", rmcp.ClassASF, rmcp.RMCPVersion)
	}
}

func TestParseASFPingGolden(t *testing.T) {
	pkt := mustParse(t, asfPingGolden)
	if !pkt.IsASF() || pkt.IsRMCPPlus() {
		t.Fatalf("expected ASF packet, got asf=%v session=%v", pkt.ASF != nil, pkt.Session != nil)
	}
	if pkt.RMCP.Version != 0x06 || pkt.RMCP.Class != rmcp.ClassASF || pkt.RMCP.Sequence != 0xff || pkt.RMCP.ACK {
		t.Fatalf("bad RMCP header: %+v", pkt.RMCP)
	}
	asf := pkt.ASF
	if asf.Enterprise != rmcp.ASFEnterpriseNumber || asf.Type != rmcp.ASFTypePingRequest ||
		asf.Tag != 0 || asf.Reserved != 0 || len(asf.Data) != 0 {
		t.Fatalf("bad ASF message: %+v", asf)
	}
	if len(pkt.Payload) != 0 || len(pkt.Body) != 0 {
		t.Fatalf("ping payload should be empty")
	}
}

func TestEncodeParseASFPongRoundTrip(t *testing.T) {
	pongData := bytes.Repeat([]byte{0x42}, 16)
	msg := &rmcp.ASFMessage{
		Enterprise: rmcp.ASFEnterpriseNumber,
		Type:       rmcp.ASFTypePingResponse,
		Tag:        0x07,
		Data:       pongData,
	}
	raw, err := rmcp.EncodeASF(0xff, msg)
	if err != nil {
		t.Fatalf("EncodeASF: %v", err)
	}
	if len(raw) != 4+9+16 {
		t.Fatalf("pong length = %d, want 29", len(raw))
	}
	pkt := mustParse(t, raw)
	if pkt.ASF.Type != rmcp.ASFTypePingResponse || pkt.ASF.Tag != 0x07 {
		t.Fatalf("bad pong header: %+v", pkt.ASF)
	}
	if !bytes.Equal(pkt.ASF.Data, pongData) {
		t.Fatalf("pong data mismatch")
	}
}

// Hand-built RMCP+ Open Session Request with independent byte layout.
func TestParseRMCPPlusOpenSessionRaw(t *testing.T) {
	body := []byte{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07}
	raw := []byte{
		0x06, 0x00, 0x00, 0x07, // RMCP: version, reserved, seq, class IPMI
		0x00,                   // AuthType/Format = NONE
		0x10,                   // Payload Type = Open Session Request (0x10), no flags
		0x00, 0x00, 0x00, 0x00, // Session ID
		0x00, 0x00, 0x00, 0x00, // Session Sequence
		0x00, 0x08, // Payload Length = 8
	}
	raw = append(raw, body...)

	pkt := mustParse(t, raw)
	s := pkt.Session
	if s == nil {
		t.Fatal("expected RMCP+ session")
	}
	if s.AuthType != 0 || s.PayloadType != rmcp.PayloadOpenSessionRequest ||
		s.Encrypted || s.Authenticated || s.SessionID != 0 || s.Sequence != 0 ||
		s.PayloadLength != 8 || s.PayloadTypeByte != 0x10 {
		t.Fatalf("bad session header: %+v", s)
	}
	if pkt.Security != nil {
		t.Fatalf("clear open-session packet must have no security frame")
	}
	if !bytes.Equal(pkt.Body, body) {
		t.Fatalf("body mismatch: %x", pkt.Body)
	}
}

func TestBuilderClearRoundTrip(t *testing.T) {
	body := make([]byte, 24)
	for i := range body {
		body[i] = byte(i)
	}
	raw, err := (&rmcp.Builder{
		Sequence:       0x00,
		PayloadType:    rmcp.PayloadOpenSessionResponse,
		SessionID:      0x0a0b0c0d,
		SequenceNumber: 0x11223344,
		Body:           body,
	}).Build()
	if err != nil {
		t.Fatalf("Build: %v", err)
	}
	if raw[0] != 0x06 || raw[3] != 0x07 || raw[4] != 0x00 || raw[5] != 0x11 {
		t.Fatalf("unexpected fixed header: % x", raw[:16])
	}
	pkt := mustParse(t, raw)
	if pkt.Session.SessionID != 0x0a0b0c0d || pkt.Session.Sequence != 0x11223344 {
		t.Fatalf("session ids mismatch: %+v", pkt.Session)
	}
	if !bytes.Equal(pkt.Body, body) {
		t.Fatalf("body round trip mismatch")
	}
}

func TestAuthenticatedEncryptedClosure(t *testing.T) {
	ciphertext := bytes.Repeat([]byte{0x5a}, 32) // block-aligned AES region
	tag := []byte{0xa0, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xab}

	b := &rmcp.Builder{
		Sequence:       0xff,
		PayloadType:    rmcp.PayloadIPMI,
		Encrypted:      true,
		Authenticated:  true,
		SessionID:      0x01020304,
		SequenceNumber: 0x00000007,
		Body:           ciphertext,
		IntegrityTag:   tag,
	}
	raw, err := b.Build(rmcp.WithIntegrityTagLength(12), rmcp.WithConfidentialityBlockSize(16))
	if err != nil {
		t.Fatalf("Build: %v", err)
	}
	// D=32 -> canonical integrity pad length 2; area = 32+2+1+1+12 = 48.
	if want := 16 + 48; len(raw) != want {
		t.Fatalf("built length = %d, want %d", len(raw), want)
	}
	if raw[5]&rmcp.PayloadEncryptFlag == 0 || raw[5]&rmcp.PayloadAuthFlag == 0 || raw[5]&rmcp.PayloadTypeMask != 0x00 {
		t.Fatalf("payload type byte flags wrong: 0x%02x", raw[5])
	}
	// Payload Length field at offset 14..15.
	if got := int(raw[14])<<8 | int(raw[15]); got != 48 {
		t.Fatalf("payload length = %d, want 48", got)
	}
	// D=32 body occupies absolute 16..47; integrity pad (2x 0xFF) is at
	// absolute 48..49; Pad Length at 50; Next Header at 51.
	if raw[48] != 0xff || raw[49] != 0xff || raw[50] != 0x02 || raw[51] != 0x07 {
		t.Fatalf("trailer layout wrong: pad=% x padLen@50=%02x next@51=%02x", raw[48:50], raw[50], raw[51])
	}

	pkt := mustParse(t, raw, rmcp.WithIntegrityTagLength(12))
	sec := pkt.Security
	if sec == nil {
		t.Fatal("missing security frame")
	}
	if !sec.Encrypted || !sec.Authenticated {
		t.Fatalf("flags not decoded: %+v", sec)
	}
	if sec.IntegrityPadLength != 2 || !bytes.Equal(sec.IntegrityPad, []byte{0xff, 0xff}) {
		t.Fatalf("bad integrity pad: len=%d pad=%x", sec.IntegrityPadLength, sec.IntegrityPad)
	}
	if sec.NextHeader != rmcp.NextHeaderIPMI || !bytes.Equal(sec.IntegrityData, tag) {
		t.Fatalf("bad trailer fields: next=0x%02x tag=%x", sec.NextHeader, sec.IntegrityData)
	}
	if !bytes.Equal(sec.Data, ciphertext) || !bytes.Equal(pkt.Body, ciphertext) {
		t.Fatalf("protected data mismatch")
	}
	if sec.PadStart != 32 || sec.PadLenPos != 34 || sec.NextHeaderPos != 35 || sec.TagStart != 36 {
		t.Fatalf("bad trailer offsets: %+v", sec)
	}
	covered := pkt.IntegrityCovered()
	if len(covered) != 48 || covered[0] != 0x00 {
		t.Fatalf("IntegrityCovered len=%d first=0x%02x", len(covered), covered[0])
	}

	// Default config auto-detects the 12-byte tag and closes the same frame.
	auto := mustParse(t, raw)
	if auto.Security == nil || auto.Security.IntegrityTagLength != 12 {
		t.Fatalf("auto tag detection failed: %+v", auto.Security)
	}
}

func TestBuilderSignerCoveredRange(t *testing.T) {
	body := bytes.Repeat([]byte{0x5a}, 32)
	tag := bytes.Repeat([]byte{0xc3}, 12)
	var captured []byte
	signCalls := 0
	raw, err := (&rmcp.Builder{
		Sequence:       0xff,
		PayloadType:    rmcp.PayloadIPMI,
		Encrypted:      true,
		Authenticated:  true,
		SessionID:      0x01020304,
		SequenceNumber: 0x00000007,
		Body:           body,
		Signer: func(covered []byte) ([]byte, error) {
			signCalls++
			captured = append([]byte(nil), covered...)
			return tag, nil
		},
	}).Build(rmcp.WithIntegrityTagLength(12), rmcp.WithConfidentialityBlockSize(16))
	if err != nil {
		t.Fatalf("Build with signer: %v", err)
	}
	if signCalls != 1 {
		t.Fatalf("signer called %d times, want 1", signCalls)
	}
	pkt := mustParse(t, raw, rmcp.WithIntegrityTagLength(12))
	if !bytes.Equal(captured, pkt.IntegrityCovered()) {
		t.Fatal("signer covered range must equal Packet.IntegrityCovered")
	}
	if !bytes.Equal(pkt.Security.IntegrityData, tag) {
		t.Fatal("signer tag not appended")
	}

	// Authenticated builder without tag or signer is an argument error.
	if _, err := (&rmcp.Builder{Authenticated: true, Body: []byte{1}}).Build(); err == nil {
		t.Fatal("expected error for authenticated builder without tag/signer")
	}
}

func TestAutoDetectTagLength16(t *testing.T) {
	body := bytes.Repeat([]byte{0x11}, 10)
	tag := bytes.Repeat([]byte{0x7e}, 16)
	raw, err := (&rmcp.Builder{
		PayloadType:   rmcp.PayloadIPMI,
		Authenticated: true,
		Body:          body,
		IntegrityTag:  tag,
	}).Build(rmcp.WithIntegrityTagLength(16))
	if err != nil {
		t.Fatalf("Build: %v", err)
	}
	pkt := mustParse(t, raw) // default auto probe
	if pkt.Security == nil || pkt.Security.IntegrityTagLength != 16 {
		t.Fatalf("expected auto-detected 16-byte tag, got %+v", pkt.Security)
	}
	if !bytes.Equal(pkt.Security.IntegrityData, tag) {
		t.Fatal("tag mismatch")
	}
}

func TestIntegrityPadClosureLengths(t *testing.T) {
	tag := make([]byte, 12)
	for d := 0; d <= 40; d++ {
		body := make([]byte, d)
		raw, err := (&rmcp.Builder{
			PayloadType:   rmcp.PayloadIPMI,
			Authenticated: true,
			Body:          body,
			IntegrityTag:  tag,
		}).Build(rmcp.WithIntegrityTagLength(12))
		if err != nil {
			t.Fatalf("d=%d Build: %v", d, err)
		}
		pkt := mustParse(t, raw, rmcp.WithIntegrityTagLength(12))
		ip := int(pkt.Security.IntegrityPadLength)
		if ip != rmcp.IntegrityPadLength(d) || ip > 3 {
			t.Fatalf("d=%d pad=%d unexpected", d, ip)
		}
		if (d+ip+2)%4 != 0 {
			t.Fatalf("d=%d pad=%d does not close 4-byte alignment", d, ip)
		}
	}
}

func TestNonCanonicalButClosedPadAccepted(t *testing.T) {
	// D=20: canonical IP=2; use IP=6 (still closes: 20+6+2=28).
	area := make([]byte, 20+6+2+12)
	for i := 20; i < 26; i++ {
		area[i] = 0xff // integrity pad
	}
	area[26] = 6    // Pad Length
	area[27] = 0x07 // Next Header
	for i := 28; i < 40; i++ {
		area[i] = byte(i) // tag
	}
	raw := buildSessionRaw(t, 0x40, 0x12345678, 1, area)
	pkt := mustParse(t, raw, rmcp.WithIntegrityTagLength(12))
	if pkt.Security.IntegrityPadLength != 6 || len(pkt.Security.IntegrityPad) != 6 {
		t.Fatalf("non-canonical pad not accepted: %+v", pkt.Security)
	}
}

func TestMalformedPadLengthOverflowNoPanic(t *testing.T) {
	raw := buildAuthenticatedSample(t)
	// Original Pad Length byte is at absolute offset 50 (D=32, IP=2).
	mutated := append([]byte(nil), raw...)
	mutated[50] = 0xff
	_, err := rmcp.Parse(mutated, rmcp.WithIntegrityTagLength(12))
	wantCode(t, err, rmcp.CodePadOverflow)

	// Default auto path must also reject rather than panic.
	if _, err := rmcp.Parse(mutated); err == nil {
		t.Fatal("auto parse of overflow pad expected error")
	}
}

func TestTrailerTruncated(t *testing.T) {
	area := []byte{0x00, 0x00, 0x00, 0x00, 0x00}
	raw := buildSessionRaw(t, 0x40, 0, 0, area)
	_, err := rmcp.Parse(raw, rmcp.WithIntegrityTagLength(12))
	wantCode(t, err, rmcp.CodeTrailerTruncated)
}

func TestBadNextHeader(t *testing.T) {
	raw := buildAuthenticatedSample(t)
	mutated := append([]byte(nil), raw...)
	mutated[51] = 0x06 // Next Header
	_, err := rmcp.Parse(mutated, rmcp.WithIntegrityTagLength(12))
	wantCode(t, err, rmcp.CodeBadNextHeader)
}

func TestBadIntegrityPadByte(t *testing.T) {
	body := bytes.Repeat([]byte{0x01}, 20) // IP=2, pad at absolute 36..37
	raw, err := (&rmcp.Builder{
		PayloadType:   rmcp.PayloadIPMI,
		Authenticated: true,
		Body:          body,
		IntegrityTag:  make([]byte, 12),
	}).Build(rmcp.WithIntegrityTagLength(12))
	if err != nil {
		t.Fatal(err)
	}
	mutated := append([]byte(nil), raw...)
	mutated[36] = 0x00
	_, err = rmcp.Parse(mutated, rmcp.WithIntegrityTagLength(12))
	wantCode(t, err, rmcp.CodeBadPadByte)

	// Disabling pad-fill check lets the same packet pass structural closure.
	pkt := mustParse(t, mutated, rmcp.WithIntegrityTagLength(12), rmcp.WithIntegrityPadFillCheck(false))
	if pkt.Security == nil {
		t.Fatal("expected frame with pad check disabled")
	}
}

func TestPadAlignmentClosureFailure(t *testing.T) {
	area := make([]byte, 30) // L-M(12)=18, not 4-aligned; PadLength at 16 = 0
	raw := buildSessionRaw(t, 0x40, 0, 0, area)
	_, err := rmcp.Parse(raw, rmcp.WithIntegrityTagLength(12))
	wantCode(t, err, rmcp.CodePadClosure)
}

func TestFlagContradictions(t *testing.T) {
	// Encoded setup payload carrying auth flag is rejected at parse.
	raw := buildSessionRaw(t, 0x92, 0, 0, []byte{1, 2, 3, 4}) // 0x92 = E|RAKP1
	_, err := rmcp.Parse(raw)
	wantCode(t, err, rmcp.CodeFlagContradiction)

	// Builder refuses the same combination.
	_, err = (&rmcp.Builder{PayloadType: rmcp.PayloadRAKP1, Authenticated: true, Body: []byte{1}}).Build()
	wantCode(t, err, rmcp.CodeFlagContradiction)

	// Encrypted non-authenticated region must be block aligned.
	rawEnc := buildSessionRaw(t, 0x80, 0, 0, []byte{1, 2, 3, 4, 5}) // E flag, 5 bytes
	_, err = rmcp.Parse(rawEnc)
	wantCode(t, err, rmcp.CodeConfAlignment)
	pkt := mustParse(t, rawEnc, rmcp.WithConfidentialityBlockSize(0))
	if pkt.Session.Encrypted != true {
		t.Fatal("encrypted flag not decoded with alignment check disabled")
	}
}

func TestVersionClassConfusionAndClassValidation(t *testing.T) {
	// Wrong version is rejected even though class is the RMCP+ class 7.
	badVersion := append([]byte{0x05, 0x00, 0x00, 0x07}, make([]byte, 12)...)
	_, err := rmcp.Parse(badVersion)
	wantCode(t, err, rmcp.CodeBadVersion)

	// The value 0x06 as version is correct; 0x06 as class selects ASF.
	pkt := mustParse(t, asfPingGolden)
	if pkt.RMCP.Version != 0x06 || pkt.RMCP.Class != rmcp.ClassASF || pkt.Session != nil {
		t.Fatalf("0x06 version/class collision not disambiguated: %+v", pkt.RMCP)
	}

	// Reserved class bits 6:5 set.
	badClassBits := []byte{0x06, 0x00, 0x00, 0x27}
	_, err = rmcp.Parse(badClassBits)
	wantCode(t, err, rmcp.CodeBadClassBits)

	// Class code 4 is reserved by the spec.
	_, err = rmcp.Parse([]byte{0x06, 0x00, 0x00, 0x04})
	wantCode(t, err, rmcp.CodeUnknownClass)

	// RMCP reserved byte nonzero.
	badReserved := []byte{0x06, 0x01, 0x00, 0x07, 0x00, 0x00}
	badReserved = append(badReserved, make([]byte, 10)...)
	_, err = rmcp.Parse(badReserved)
	wantCode(t, err, rmcp.CodeBadReserved)

	// AuthType high nibble reserved.
	badAuth := []byte{0x06, 0x00, 0x00, 0x07, 0x10, 0x00}
	badAuth = append(badAuth, make([]byte, 10)...)
	_, err = rmcp.Parse(badAuth)
	wantCode(t, err, rmcp.CodeBadAuthType)
}

func TestPayloadLengthClosure(t *testing.T) {
	body := []byte{0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08}
	raw := buildSessionRaw(t, 0x10, 0, 0, body) // plen = len(body)

	// Declared length larger than actual area.
	big := append([]byte(nil), raw...)
	big[14], big[15] = 0x00, 0x09
	_, err := rmcp.Parse(big)
	wantCode(t, err, rmcp.CodeLengthMismatch)

	// Declared length smaller than area (strict exact closure).
	small := append([]byte(nil), raw...)
	small[14], small[15] = 0x00, 0x07
	_, err = rmcp.Parse(small)
	wantCode(t, err, rmcp.CodeLengthMismatch)

	// Trailing byte violates closure.
	trailing := append(append([]byte(nil), raw...), 0x00)
	_, err = rmcp.Parse(trailing)
	wantCode(t, err, rmcp.CodeLengthMismatch)

	// With closure check disabled the shorter declared length is honored.
	pkt := mustParse(t, small, rmcp.WithLengthClosureCheck(false))
	if len(pkt.Payload) != 7 {
		t.Fatalf("payload length = %d, want 7", len(pkt.Payload))
	}
}

func TestRMCPACK(t *testing.T) {
	ack := rmcp.EncodeACK(0x05, rmcp.ClassIPMI)
	if !bytes.Equal(ack, []byte{0x06, 0x00, 0x05, 0x87}) {
		t.Fatalf("unexpected ACK bytes: % x", ack)
	}
	pkt := mustParse(t, ack)
	if !pkt.RMCP.ACK || pkt.RMCP.Class != rmcp.ClassIPMI || pkt.Session != nil || pkt.ASF != nil {
		t.Fatalf("bad ACK packet: %+v", pkt.RMCP)
	}
	_, err := rmcp.Parse(append(append([]byte(nil), ack...), 0x00))
	wantCode(t, err, rmcp.CodeLengthMismatch)
}

func TestASFBadEnterprise(t *testing.T) {
	bad := append([]byte(nil), asfPingGolden...)
	bad[4] = 0x01
	_, err := rmcp.Parse(bad)
	wantCode(t, err, rmcp.CodeBadASFEnterprise)
	// Enterprise check can be relaxed for OEM ASF extensions.
	mustParse(t, bad, rmcp.WithASFEnterpriseCheck(false))
}

func TestTruncatedInputsNeverPanic(t *testing.T) {
	inputs := [][]byte{
		nil,
		{},
		{0x06},
		{0x06, 0x00},
		{0x06, 0x00, 0xff},
		{0x06, 0x00, 0xff, 0x07},
		{0x06, 0x00, 0x00, 0x07, 0x00, 0x40, 0x00, 0x00},
		{0x06, 0x00, 0x00, 0x07, 0x00, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05},
		{0x06, 0x00, 0xff, 0x06, 0x00, 0x00, 0x11, 0xbe, 0x80},
	}
	for i, in := range inputs {
		func() {
			defer func() {
				if r := recover(); r != nil {
					t.Fatalf("input %d (% x) panicked: %v", i, in, r)
				}
			}()
			_, _ = rmcp.Parse(in)
			_, _ = rmcp.Parse(in, rmcp.WithIntegrityTagLength(12))
		}()
	}
}

func TestConfidentialityPaddingHelper(t *testing.T) {
	for n := 0; n <= 64; n++ {
		plain := bytes.Repeat([]byte{0x33}, n)
		padded := rmcp.AppendConfidentialityPadding(plain, rmcp.AESBlockSize)
		if len(padded)%rmcp.AESBlockSize != 0 {
			t.Fatalf("n=%d padded length %d not block aligned", n, len(padded))
		}
		padLen := int(padded[len(padded)-1])
		if padLen > rmcp.MaxConfidentialityPadLength {
			t.Fatalf("n=%d pad length %d exceeds 15", n, padLen)
		}
		got, gotPad, err := rmcp.UnpadConfidentiality(padded, rmcp.AESBlockSize)
		if err != nil {
			t.Fatalf("n=%d unpad: %v", n, err)
		}
		if gotPad != padLen || !bytes.Equal(got, plain) {
			t.Fatalf("n=%d round trip mismatch pad=%d", n, gotPad)
		}
	}

	// The FreeIPMI-style off-by-one: Pad Length 0x10 (16) is illegal.
	bad := make([]byte, 16)
	bad[15] = 0x10
	err := rmcp.ValidateConfidentialityPadding(bad, rmcp.AESBlockSize)
	wantCode(t, err, rmcp.CodeConfPadLength)

	// Misaligned decrypted buffer.
	err = rmcp.ValidateConfidentialityPadding(make([]byte, 15), rmcp.AESBlockSize)
	wantCode(t, err, rmcp.CodeConfAlignment)
}

func TestStreamDecoderAndEncoder(t *testing.T) {
	asfRaw := asfPingGolden
	authRaw := buildAuthenticatedSample(t)

	var stream bytes.Buffer
	stream.Write(asfRaw)
	stream.Write(authRaw)

	dec := rmcp.NewStreamDecoder(&stream, rmcp.WithIntegrityTagLength(12))
	first, err := dec.ReadPacket()
	if err != nil {
		t.Fatalf("ReadPacket 1: %v", err)
	}
	if !first.IsASF() {
		t.Fatal("first stream packet should be ASF")
	}
	second, err := dec.ReadPacket()
	if err != nil {
		t.Fatalf("ReadPacket 2: %v", err)
	}
	if !second.IsRMCPPlus() || second.Security == nil {
		t.Fatal("second stream packet should be authenticated RMCP+")
	}
	if _, err := dec.ReadPacket(); !errors.Is(err, io.EOF) {
		t.Fatalf("third ReadPacket err = %v, want io.EOF", err)
	}

	// Truncated stream mid-payload.
	truncated := bytes.NewReader(authRaw[:len(authRaw)-5])
	td := rmcp.NewStreamDecoder(truncated, rmcp.WithIntegrityTagLength(12))
	if _, err := td.ReadPacket(); err == nil {
		t.Fatal("expected truncation error")
	} else {
		var ve *rmcp.ValidationError
		if !errors.As(err, &ve) || ve.Code != rmcp.CodeTruncated {
			t.Fatalf("expected CodeTruncated, got %v", err)
		}
	}

	// StreamEncoder writes a builder packet and the decoder reads it back.
	var out bytes.Buffer
	enc := rmcp.NewStreamEncoder(&out)
	built, err := enc.WriteBuilder(&rmcp.Builder{
		PayloadType: rmcp.PayloadIPMI,
		Body:        []byte{0xde, 0xad, 0xbe, 0xef},
	})
	if err != nil {
		t.Fatalf("WriteBuilder: %v", err)
	}
	rd := rmcp.NewStreamDecoder(&out)
	pkt := mustParse(t, built)
	streamPkt, err := rd.ReadPacket()
	if err != nil {
		t.Fatalf("stream readback: %v", err)
	}
	if !bytes.Equal(streamPkt.Body, pkt.Body) {
		t.Fatal("stream encoder/decoder body mismatch")
	}
}

func TestCodeOfAndSentinels(t *testing.T) {
	if rmcp.CodeOf(nil) != "" {
		t.Fatal("CodeOf(nil) should be empty")
	}
	err := fmt.Errorf("wrap: %w", &rmcp.ValidationError{Code: rmcp.CodePadOverflow})
	if rmcp.CodeOf(err) != rmcp.CodePadOverflow || !rmcp.IsValidation(err) {
		t.Fatal("error classification failed")
	}
}

// --- test helpers that build raw session frames ---

func buildSessionRaw(t *testing.T, ptypeByte byte, sid, seq uint32, area []byte) []byte {
	t.Helper()
	raw := make([]byte, 0, rmcp.FixedHeaderSize+len(area))
	raw = append(raw, 0x06, 0x00, 0x00, 0x07)
	raw = append(raw, 0x00, ptypeByte)
	raw = append(raw, byte(sid>>24), byte(sid>>16), byte(sid>>8), byte(sid))
	raw = append(raw, byte(seq>>24), byte(seq>>16), byte(seq>>8), byte(seq))
	raw = append(raw, byte(len(area)>>8), byte(len(area)))
	raw = append(raw, area...)
	return raw
}

// buildAuthenticatedSample mirrors TestAuthenticatedEncryptedClosure so
// mutation-based tests share a known layout (pad length byte at offset 50,
// next header at 51).
func buildAuthenticatedSample(t *testing.T) []byte {
	t.Helper()
	raw, err := (&rmcp.Builder{
		Sequence:       0xff,
		PayloadType:    rmcp.PayloadIPMI,
		Encrypted:      true,
		Authenticated:  true,
		SessionID:      0x01020304,
		SequenceNumber: 0x00000007,
		Body:           bytes.Repeat([]byte{0x5a}, 32),
		IntegrityTag:   bytes.Repeat([]byte{0xa5}, 12),
	}).Build(rmcp.WithIntegrityTagLength(12), rmcp.WithConfidentialityBlockSize(16))
	if err != nil {
		t.Fatalf("build sample: %v", err)
	}
	return raw
}
