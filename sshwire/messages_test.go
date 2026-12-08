package sshwire

import (
	"bytes"
	"errors"
	"testing"
)

func buildKEXInit(t *testing.T, cookie []byte, follows bool) []byte {
	t.Helper()
	return kexPayload(cookie, follows)
}

func kexPayload(cookie []byte, follows bool) []byte {
	b := []byte{MsgKEXInit}
	b = AppendString(b, cookie)
	for _, list := range [][]byte{
		[]byte("curve25519-sha256,ecdh-sha2-nistp256"),
		[]byte("ssh-ed25519,rsa-sha2-512"),
		[]byte("aes256-gcm@openssh.com"),
		[]byte("aes256-gcm@openssh.com"),
		[]byte("hmac-sha2-256"),
		[]byte("hmac-sha2-256"),
		[]byte("none"),
		[]byte("none"),
		[]byte(""),
		[]byte(""),
	} {
		b = AppendString(b, list)
	}
	b = AppendBool(b, follows)
	b = AppendUint32(b, 0)
	return b
}

func TestParseKEXInit(t *testing.T) {
	cookie := bytes.Repeat([]byte{0x42}, 16)
	payload := buildKEXInit(t, cookie, true)
	k, err := ParseKEXInit(payload)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(k.Cookie, cookie) {
		t.Fatal("cookie alias lost")
	}
	if len(k.KEXAlgorithms) != 2 || string(k.KEXAlgorithms[0]) != "curve25519-sha256" {
		t.Fatalf("kex algs: %v", k.KEXAlgorithms)
	}
	if len(k.EncryptionC2S) != 1 || k.LanguagesC2S != nil {
		t.Fatal("list decode wrong")
	}
	if !k.FirstKEXPacketFollows {
		t.Fatal("follows flag")
	}

	if _, err := ParseKEXInit(append([]byte{MsgNewKeys}, payload[1:]...)); !errors.Is(err, ErrUnexpectedType) {
		t.Fatalf("type check: %v", err)
	}
	badCookie := buildKEXInit(t, bytes.Repeat([]byte{1}, 15), false)
	if _, err := ParseKEXInit(badCookie); err == nil {
		t.Fatal("short cookie must fail")
	}
	badReserved := buildKEXInit(t, cookie, false)
	putBE32(badReserved[len(badReserved)-4:], 9)
	if _, err := ParseKEXInit(badReserved); !errors.Is(err, ErrReservedNonZero) {
		t.Fatalf("reserved: %v", err)
	}
	truncated := payload[:len(payload)-5]
	if _, err := ParseKEXInit(truncated); !errors.Is(err, ErrTruncated) {
		t.Fatalf("truncation: %v", err)
	}
}

func TestParseChannelControl(t *testing.T) {
	open := []byte{MsgChannelOpen}
	open = AppendString(open, []byte("session"))
	open = AppendUint32(open, 7)   // sender
	open = AppendUint32(open, 100) // window
	open = AppendUint32(open, 32768)
	m, err := ParseChannelControl(open)
	if err != nil {
		t.Fatal(err)
	}
	if m.Type != MsgChannelOpen || string(m.ChannelType) != "session" ||
		m.Sender != 7 || m.InitialWindow != 100 || m.MaxPacket != 32768 {
		t.Fatalf("open: %+v", m)
	}

	confirm := []byte{MsgChannelConfirm}
	confirm = AppendUint32(confirm, 7)
	confirm = AppendUint32(confirm, 3)
	confirm = AppendUint32(confirm, 200)
	confirm = AppendUint32(confirm, 4096)
	m, err = ParseChannelControl(confirm)
	if err != nil || m.Recipient != 7 || m.Sender != 3 || m.MaxPacket != 4096 {
		t.Fatalf("confirm: %+v %v", m, err)
	}

	fail := []byte{MsgChannelFailure}
	fail = AppendUint32(fail, 3)
	fail = AppendUint32(fail, 1)
	fail = AppendString(fail, []byte("administratively prohibited"))
	fail = AppendString(fail, []byte("en"))
	m, err = ParseChannelControl(fail)
	if err != nil || m.Reason != 1 || string(m.Description) != "administratively prohibited" || string(m.Language) != "en" {
		t.Fatalf("failure: %+v %v", m, err)
	}

	win := []byte{MsgChannelWindow}
	win = AppendUint32(win, 9)
	win = AppendUint32(win, 500)
	m, err = ParseChannelControl(win)
	if err != nil || m.BytesToAdd != 500 || m.Recipient != 9 {
		t.Fatalf("window: %+v %v", m, err)
	}

	for _, typ := range []byte{MsgChannelEOF, MsgChannelClose} {
		p := []byte{typ}
		p = AppendUint32(p, 11)
		m, err = ParseChannelControl(p)
		if err != nil || m.Recipient != 11 {
			t.Fatalf("eof/close: %+v %v", m, err)
		}
	}

	if _, err := ParseChannelControl([]byte{MsgChannelData, 0, 0, 0, 1}); !errors.Is(err, ErrUnexpectedType) {
		t.Fatalf("data must be rejected: %v", err)
	}
	if _, err := ParseChannelControl([]byte{MsgChannelClose, 0, 0}); !errors.Is(err, ErrTruncated) {
		t.Fatalf("truncated close: %v", err)
	}
}

func TestEncoderRoundTrip(t *testing.T) {
	enc, err := NewEncoder(8, zeroReader{})
	if err != nil {
		t.Fatal(err)
	}
	payload := []byte{MsgKEXInit, 1, 2, 3, 4, 5}
	frame, err := enc.Packet(payload)
	if err != nil {
		t.Fatal(err)
	}
	r, _ := NewReader(WithBinaryOnly(), WithBlockSize(8), WithBufferSize(256))
	_, _ = r.Write(frame)
	pk, err := r.NextPacket()
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(pk.Payload, payload) {
		t.Fatalf("payload: %v", pk.Payload)
	}
	if len(pk.Padding) < 4 || (len(frame))%8 != 0 {
		t.Fatalf("alignment: frame=%d pad=%d", len(frame), len(pk.Padding))
	}
	// Block size 1 and standalone variant.
	frame2, err := EncodePacket(nil, []byte{MsgNewKeys}, 1, zeroReader{})
	if err != nil {
		t.Fatal(err)
	}
	r2, _ := NewReader(WithBinaryOnly())
	_, _ = r2.Write(frame2)
	if _, err := r2.NextPacket(); err != nil {
		t.Fatal(err)
	}
}

type zeroReader struct{}

func (zeroReader) Read(p []byte) (int, error) {
	for i := range p {
		p[i] = 0
	}
	return len(p), nil
}
