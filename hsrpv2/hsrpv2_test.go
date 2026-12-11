package hsrpv2

import (
	"bytes"
	"net/netip"
	"testing"
)

func mustAddr(t *testing.T, s string) netip.Addr {
	t.Helper()
	addr, err := netip.ParseAddr(s)
	if err != nil {
		t.Fatalf("parse addr %q: %v", s, err)
	}
	return addr
}

func validV4Message(t *testing.T) *Message {
	t.Helper()
	msg := &Message{
		Header: Header{
			Opcode:    OpHello,
			State:     StateActive,
			GroupID:   12,
			TTL:       1,
			IPVersion: IPv4,
			SenderID:  0x1122334455667788,
		},
		GroupState: GroupStateTLV{HelloTime: 3000, HoldTime: 10000},
	}
	msg.GroupState.SetActiveAddr(mustAddr(t, "192.0.2.1"))
	msg.GroupState.SetStandbyAddr(mustAddr(t, "192.0.2.2"))
	return msg
}

func TestRoundTrip(t *testing.T) {
	t.Parallel()

	cases := []struct {
		name string
		msg  func(t *testing.T) *Message
		want int
	}{
		{
			name: "ipv4_no_auth",
			msg:  validV4Message,
			want: HeaderLength + tlvHeaderLength + GroupStateTLVLength,
		},
		{
			name: "ipv4_text_auth",
			msg: func(t *testing.T) *Message {
				msg := validV4Message(t)
				auth, err := NewTextAuthTLV("cisco")
				if err != nil {
					t.Fatal(err)
				}
				msg.Auth = auth
				return msg
			},
			want: HeaderLength + tlvHeaderLength + GroupStateTLVLength +
				tlvHeaderLength + TextAuthTLVLength,
		},
		{
			name: "ipv4_md5_auth",
			msg: func(t *testing.T) *Message {
				msg := validV4Message(t)
				md5 := &MD5AuthTLV{Flags: 1, Sequence: 42}
				for i := range md5.Digest {
					md5.Digest[i] = byte(i + 1)
				}
				msg.Auth = md5
				return msg
			},
			want: HeaderLength + tlvHeaderLength + GroupStateTLVLength +
				tlvHeaderLength + MD5AuthTLVLength,
		},
		{
			name: "ipv6_no_auth",
			msg: func(t *testing.T) *Message {
				msg := validV4Message(t)
				msg.Header.IPVersion = IPv6
				msg.GroupState.SetActiveAddr(mustAddr(t, "2001:db8::1"))
				msg.GroupState.SetStandbyAddr(mustAddr(t, "2001:db8::2"))
				return msg
			},
			want: HeaderLength + tlvHeaderLength + GroupStateTLVLength,
		},
	}

	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			t.Parallel()
			msg := tc.msg(t)
			wire, err := Marshal(msg)
			if err != nil {
				t.Fatalf("marshal: %v", err)
			}
			if len(wire) != tc.want {
				t.Fatalf("wire length = %d, want %d", len(wire), tc.want)
			}

			decoded, err := Unmarshal(wire)
			if err != nil {
				t.Fatalf("unmarshal: %v", err)
			}
			reencoded, err := Marshal(decoded)
			if err != nil {
				t.Fatalf("re-marshal: %v", err)
			}
			if !bytes.Equal(wire, reencoded) {
				t.Fatalf("round trip not byte identical\n first: %x\n second: %x", wire, reencoded)
			}
			if decoded.Header != msg.Header || decoded.GroupState != msg.GroupState {
				t.Fatalf("decoded struct differs from input")
			}
		})
	}
}
