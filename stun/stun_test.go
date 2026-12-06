package stun

import (
	"bytes"
	"net"
	"testing"
)

func TestMessageTypeRoundTrip(t *testing.T) {
	cases := []struct {
		method, class, wire uint16
	}{
		{MethodBinding, ClassRequest, 0x0001},
		{MethodAllocate, ClassRequest, 0x0003},
		{MethodRefresh, ClassRequest, 0x0004},
		{MethodCreatePermission, ClassRequest, 0x0008},
		{MethodChannelBind, ClassRequest, 0x0009},
		{MethodSend, ClassIndication, 0x0016},
		{MethodData, ClassIndication, 0x0017},
		{MethodAllocate, ClassErrorResponse, 0x0113},
		{MethodAllocate, ClassSuccess, 0x0103},
	}
	for _, c := range cases {
		if got := MessageType(c.method, c.class); got != c.wire {
			t.Fatalf("MessageType(%#x,%#x) = %#x, want %#x", c.method, c.class, got, c.wire)
		}
		m, cl := DecodeType(c.wire)
		if m != c.method || cl != c.class {
			t.Fatalf("DecodeType(%#x) = (%#x,%#x), want (%#x,%#x)", c.wire, m, cl, c.method, c.class)
		}
	}
}

func TestXORMappedAddressVector(t *testing.T) {
	// RFC 5769 §2.2 reference vector: 192.0.2.1:32853 encodes as
	// port 0xA147 and address E1 12 A6 43.
	addr := &AddrValue{Family: FamilyIPv4, Port: 32853, IP: net.ParseIP("192.0.2.1").To4()}
	raw := encodeAddress(addr, true, [12]byte{})
	want := []byte{0x00, 0x01, 0xA1, 0x47, 0xE1, 0x12, 0xA6, 0x43}
	if !bytes.Equal(raw, want) {
		t.Fatalf("XOR-MAPPED-ADDRESS encoding = % X, want % X", raw, want)
	}
	decoded, err := decodeAddressXOR(raw, [12]byte{})
	if err != nil {
		t.Fatal(err)
	}
	if decoded.Port != 32853 || !decoded.IP.Equal(net.IPv4(192, 0, 2, 1)) {
		t.Fatalf("XOR decode = %v:%d", decoded.IP, decoded.Port)
	}
}

func TestXORIPv6AddressRoundTrip(t *testing.T) {
	txn := [12]byte{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12}
	ip := net.ParseIP("2001:db8::1")
	addr := &AddrValue{Family: FamilyIPv6, Port: 44321, IP: ip}
	raw := encodeAddress(addr, true, txn)
	if len(raw) != 20 {
		t.Fatalf("IPv6 XOR address length = %d, want 20", len(raw))
	}
	decoded, err := decodeAddressXOR(raw, txn)
	if err != nil {
		t.Fatal(err)
	}
	if decoded.Port != 44321 || !decoded.IP.Equal(ip) {
		t.Fatalf("IPv6 round trip = %v:%d", decoded.IP, decoded.Port)
	}
}

func TestMarshalUnmarshalRoundTrip(t *testing.T) {
	txn, _ := NewTransactionID()
	msg := NewMessage(MethodAllocate, ClassRequest, txn)
	msg.AddString(AttrUsername, "alice")
	msg.AddUint32(AttrLifetime, 600)
	msg.AddBytes(AttrRequestedTransport, []byte{17, 0, 0, 0})
	msg.AddXORAddress(AttrXORPeerAddress, &AddrValue{
		Family: FamilyIPv4, Port: 5000, IP: net.ParseIP("198.51.100.7").To4(),
	})

	data, err := msg.Marshal(nil, false)
	if err != nil {
		t.Fatal(err)
	}
	if len(data) != HeaderSize+12+8+8+12 {
		t.Fatalf("wire length = %d, want %d", len(data), HeaderSize+12+8+8+12)
	}
	parsed, err := Unmarshal(data)
	if err != nil {
		t.Fatal(err)
	}
	if parsed.Method != MethodAllocate || parsed.Class != ClassRequest {
		t.Fatal("method/class mismatch")
	}
	if parsed.TransactionID != txn {
		t.Fatal("transaction id mismatch")
	}
	ltAttr, _ := parsed.Get(AttrLifetime)
	lt, err := ltAttr.Uint32()
	if err != nil || lt != 600 {
		t.Fatalf("LIFETIME = %d, err=%v", lt, err)
	}
	peerAttr, found := parsed.Get(AttrXORPeerAddress)
	if !found {
		t.Fatal("XOR-PEER-ADDRESS missing")
	}
	peer, err := peerAttr.XORAddress(txn)
	if err != nil || peer.Port != 5000 || !peer.IP.Equal(net.IPv4(198, 51, 100, 7)) {
		t.Fatalf("peer = %+v err=%v", peer, err)
	}
}

func TestMessageIntegrityAndFingerprint(t *testing.T) {
	key := LongTermKey("alice", "realm.example", "secret")
	txn, _ := NewTransactionID()
	msg := NewMessage(MethodAllocate, ClassRequest, txn)
	msg.AddString(AttrUsername, "alice")
	msg.AddString(AttrRealm, "realm.example")
	msg.AddString(AttrNonce, "nonce-1234")

	wire, err := msg.Marshal(key, true)
	if err != nil {
		t.Fatal(err)
	}
	parsed, err := Unmarshal(wire)
	if err != nil {
		t.Fatal(err)
	}
	if err := parsed.VerifyFingerprint(); err != nil {
		t.Fatalf("fingerprint verify: %v", err)
	}
	if err := parsed.VerifyIntegrity(key); err != nil {
		t.Fatalf("integrity verify: %v", err)
	}

	// Wrong key must be rejected.
	other := LongTermKey("alice", "realm.example", "wrong")
	if err := parsed.VerifyIntegrity(other); err != ErrBadIntegrity {
		t.Fatalf("wrong key error = %v, want ErrBadIntegrity", err)
	}

	// Tampering with any authenticated byte breaks the HMAC.
	tampered := append([]byte(nil), wire...)
	tampered[HeaderSize] ^= 0xFF
	bad, err := Unmarshal(tampered)
	if err != nil {
		t.Fatal(err)
	}
	if err := bad.VerifyIntegrity(key); err != ErrBadIntegrity {
		t.Fatalf("tampered HMAC error = %v", err)
	}
}

func TestFingerprintCorruptionRejected(t *testing.T) {
	key := LongTermKey("user", "realm", "pass")
	txn, _ := NewTransactionID()
	msg := NewMessage(MethodBinding, ClassRequest, txn)
	wire, err := msg.Marshal(key, true)
	if err != nil {
		t.Fatal(err)
	}

	corrupt := append([]byte(nil), wire...)
	corrupt[len(corrupt)-1] ^= 0x01
	parsed, err := Unmarshal(corrupt)
	if err != nil {
		t.Fatal(err)
	}
	if err := parsed.VerifyFingerprint(); err != ErrBadFingerprint {
		t.Fatalf("corrupt fingerprint error = %v, want ErrBadFingerprint", err)
	}
}

func TestFingerprintMustBeLast(t *testing.T) {
	// Hand-craft a message where FINGERPRINT is followed by another TLV.
	txn, _ := NewTransactionID()
	msg := NewMessage(MethodBinding, ClassRequest, txn)
	wire, err := msg.Marshal([]byte("0123456789abcdef"), true)
	if err != nil {
		t.Fatal(err)
	}
	// Append a dummy LIFETIME TLV after FINGERPRINT and fix header length.
	extra := []byte{0x00, 0x0D, 0x00, 0x04, 0, 0, 0x02, 0x58}
	out := append(wire[:len(wire)], extra...)
	bodyLen := len(out) - HeaderSize
	out[2] = byte(bodyLen >> 8)
	out[3] = byte(bodyLen)
	if _, err := Unmarshal(out); err != ErrFingerprintPosition {
		t.Fatalf("error = %v, want ErrFingerprintPosition", err)
	}
}

func TestStrictHeaderValidation(t *testing.T) {
	txn, _ := NewTransactionID()
	msg := NewMessage(MethodBinding, ClassRequest, txn)
	wire, _ := msg.Marshal(nil, false)

	if _, err := Unmarshal(wire[:HeaderSize-1]); err != ErrShortMessage {
		t.Fatalf("short error = %v", err)
	}
	badCookie := append([]byte(nil), wire...)
	badCookie[4] ^= 0xFF
	if _, err := Unmarshal(badCookie); err != ErrBadCookie {
		t.Fatalf("cookie error = %v", err)
	}
	badLen := append([]byte(nil), wire...)
	badLen[3]++
	if _, err := Unmarshal(badLen); err != ErrBadLength {
		t.Fatalf("length error = %v", err)
	}
}

func TestChannelDataRoundTripAndDemux(t *testing.T) {
	payload := []byte("media-packet")
	frame := MarshalChannelData(0x5000, payload)
	if len(frame) != 4+12 { // 11 data bytes padded to 12
		t.Fatalf("channel frame length = %d", len(frame))
	}
	parsed, err := UnmarshalChannelData(frame)
	if err != nil {
		t.Fatal(err)
	}
	if parsed.Number != 0x5000 || !bytes.Equal(parsed.Data, payload) {
		t.Fatalf("channel parse = %+v", parsed)
	}

	if kind, _ := Demux(frame); kind != FrameChannel {
		t.Fatal("expected ChannelData demux")
	}

	stunMsg, _ := NewMessage(MethodBinding, ClassRequest, [12]byte{}).Marshal(nil, false)
	if kind, _ := Demux(stunMsg); kind != FrameSTUN {
		t.Fatal("expected STUN demux")
	}

	bad := MarshalChannelData(0x3FFF, payload)
	if _, err := UnmarshalChannelData(bad); err == nil {
		t.Fatal("channel number below 0x4000 must be rejected")
	}
}

func TestErrorCodeAttribute(t *testing.T) {
	msg := NewMessage(MethodAllocate, ClassErrorResponse, [12]byte{})
	msg.AddErrorCode(437, "Allocation Mismatch")
	wire, err := msg.Marshal(nil, false)
	if err != nil {
		t.Fatal(err)
	}
	parsed, err := Unmarshal(wire)
	if err != nil {
		t.Fatal(err)
	}
	errAttr, _ := parsed.Get(AttrErrorCode)
	code, reason, err := errAttr.ErrorCode()
	if err != nil || code != 437 || reason != "Allocation Mismatch" {
		t.Fatalf("error code = %d %q err=%v", code, reason, err)
	}
}

func TestUnknownRequiredAttributeRecorded(t *testing.T) {
	txn, _ := NewTransactionID()
	msg := NewMessage(MethodAllocate, ClassRequest, txn)
	msg.Add(uint16(0x0023), []byte{1, 2, 3, 4})
	wire, err := msg.Marshal(nil, false)
	if err != nil {
		t.Fatal(err)
	}
	parsed, err := Unmarshal(wire)
	if err != nil {
		t.Fatalf("parser should not hard-fail: %v", err)
	}
	if len(parsed.UnknownRequired) != 1 || parsed.UnknownRequired[0] != 0x0023 {
		t.Fatalf("UnknownRequired = %v", parsed.UnknownRequired)
	}

	// 0x8000+ types are comprehension-optional and must not be flagged.
	msg2 := NewMessage(MethodAllocate, ClassRequest, txn)
	msg2.Add(uint16(0x8030), []byte{1, 2})
	wire2, _ := msg2.Marshal(nil, false)
	parsed2, err := Unmarshal(wire2)
	if err != nil || len(parsed2.UnknownRequired) != 0 {
		t.Fatalf("optional attribute flagged: %v %v", parsed2.UnknownRequired, err)
	}
}
