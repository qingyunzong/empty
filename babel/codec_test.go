package babel

import (
	"bytes"
	"encoding/hex"
	"net/netip"
	"testing"
)

func mustAddr(t *testing.T, s string) netip.Addr {
	t.Helper()
	addr, err := netip.ParseAddr(s)
	if err != nil {
		t.Fatalf("parse address %q: %v", s, err)
	}
	return addr
}

func mustPrefix(t *testing.T, s string) netip.Prefix {
	t.Helper()
	prefix, err := netip.ParsePrefix(s)
	if err != nil {
		t.Fatalf("parse prefix %q: %v", s, err)
	}
	return prefix
}

func TestPacketEncodingGoldenAndRoundTrip(t *testing.T) {
	routerID := RouterID{1, 2, 3, 4, 5, 6, 7, 8}
	dstPrefix := mustPrefix(t, "10.0.0.0/8")
	nextHop := mustAddr(t, "192.0.2.1")
	source := mustAddr(t, "192.0.2.2")
	p := &Packet{TLVs: []TLV{
		Hello{Flags: 0, SeqNo: 1, Interval: 100},
		IHU{AE: AEIPv4, RxCost: 256, Interval: 100, Address: source},
		RouterIDTLV{RouterID: routerID},
		NextHopTLV{AE: AEIPv4, NextHop: nextHop},
		Update{
			AE:       AEIPv4,
			Flags:    UpdatePrefixFlag,
			Prefix:   dstPrefix,
			Interval: 100,
			SeqNo:    7,
			Metric:   10,
			RouterID: routerID,
		},
		AckRequest{Opaque: 0x1234, Interval: 20},
		Ack{Opaque: 0x1234},
	}}

	wire, err := Encode(p)
	if err != nil {
		t.Fatalf("encode: %v", err)
	}
	wantHeader := []byte{Magic, Version}
	if !bytes.Equal(wire[:2], wantHeader) {
		t.Fatalf("header = %x, want %x", wire[:2], wantHeader)
	}
	if got, want := int(wire[2])<<8|int(wire[3]), len(wire)-HeaderSize; got != want {
		t.Fatalf("body length = %d, want %d", got, want)
	}
	wantHello := []byte{4, 6, 0, 0, 0, 1, 0, 100}
	if !bytes.Equal(wire[4:12], wantHello) {
		t.Fatalf("Hello wire = %x, want %x", wire[4:12], wantHello)
	}

	decoded, err := Decode(wire, source)
	if err != nil {
		t.Fatalf("decode: %v", err)
	}
	if len(decoded.TLVs) != len(p.TLVs) {
		t.Fatalf("decoded %d TLVs, want %d", len(decoded.TLVs), len(p.TLVs))
	}
	up, ok := decoded.TLVs[4].(Update)
	if !ok {
		t.Fatalf("decoded update type %T", decoded.TLVs[4])
	}
	if up.Prefix != dstPrefix || up.SeqNo != 7 || up.Metric != 10 {
		t.Fatalf("decoded update = %+v", up)
	}
	if !up.HasNextHop || up.NextHop != nextHop {
		t.Fatalf("next hop = %v/%v, want %v", up.NextHop, up.HasNextHop, nextHop)
	}
	if !up.HasRouterID || up.RouterID != routerID {
		t.Fatalf("router-id = %v/%v, want %v", up.RouterID, up.HasRouterID, routerID)
	}

	wire2, err := Encode(decoded)
	if err != nil {
		t.Fatalf("re-encode: %v", err)
	}
	if !bytes.Equal(wire, wire2) {
		t.Fatalf("round-trip changed packet\n got %s\nwant %s", hex.EncodeToString(wire2), hex.EncodeToString(wire))
	}
}

func TestPrefixCompressionRoundTripIPv4AndIPv6(t *testing.T) {
	id := RouterID{9, 9, 9, 9, 9, 9, 9, 9}
	tests := []struct {
		name    string
		first   netip.Prefix
		second  netip.Prefix
		ae      AddressEncoding
		omitted uint8
	}{
		{
			name:    "ipv4",
			first:   mustPrefix(t, "10.0.0.0/8"),
			second:  mustPrefix(t, "10.1.0.0/16"),
			ae:      AEIPv4,
			omitted: 1,
		},
		{
			name:    "ipv6",
			first:   mustPrefix(t, "2001:db8:aaaa:bbbb::/64"),
			second:  mustPrefix(t, "2001:db8:aaaa:bbbb:cccc::/80"),
			ae:      AEIPv6,
			omitted: 8,
		},
	}
	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			p := &Packet{TLVs: []TLV{
				RouterIDTLV{RouterID: id},
				Update{AE: tc.ae, Flags: UpdatePrefixFlag, Prefix: tc.first, Interval: 100, SeqNo: 1, Metric: 0, RouterID: id},
				Update{AE: tc.ae, Flags: UpdatePrefixFlag, Prefix: tc.second, Omitted: tc.omitted, Interval: 100, SeqNo: 1, Metric: 5, RouterID: id},
			}}
			wire, err := Encode(p)
			if err != nil {
				t.Fatalf("encode: %v", err)
			}
			decoded, err := Decode(wire)
			if err != nil {
				t.Fatalf("decode: %v", err)
			}
			up := decoded.TLVs[2].(Update)
			if up.Prefix != tc.second {
				t.Fatalf("compressed prefix = %s, want %s", up.Prefix, tc.second)
			}
			if up.Omitted != tc.omitted {
				t.Fatalf("omitted = %d, want %d", up.Omitted, tc.omitted)
			}
			rewritten, err := Encode(decoded)
			if err != nil {
				t.Fatalf("re-encode: %v", err)
			}
			if !bytes.Equal(wire, rewritten) {
				t.Fatalf("compressed packet did not round-trip byte-for-byte")
			}
		})
	}
}

func TestRouteAndSeqNoRequestRoundTrip(t *testing.T) {
	id := RouterID{0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xf0, 0x01, 0x02}
	prefix := mustPrefix(t, "2001:db8::/32")
	p := &Packet{TLVs: []TLV{
		RouteRequest{AE: AEIPv6, Prefix: prefix},
		SeqNoRequest{AE: AEIPv6, Prefix: prefix, SeqNo: 100, HopCount: 8, RouterID: id},
		RouteRequest{AE: AEWildcard},
	}}
	wire, err := Encode(p)
	if err != nil {
		t.Fatalf("encode: %v", err)
	}
	decoded, err := Decode(wire)
	if err != nil {
		t.Fatalf("decode: %v", err)
	}
	rr := decoded.TLVs[0].(RouteRequest)
	if rr.Prefix != prefix {
		t.Fatalf("route request prefix = %s", rr.Prefix)
	}
	sr := decoded.TLVs[1].(SeqNoRequest)
	if sr.Prefix != prefix || sr.SeqNo != 100 || sr.HopCount != 8 || sr.RouterID != id {
		t.Fatalf("seqno request = %+v", sr)
	}
	wild := decoded.TLVs[2].(RouteRequest)
	if wild.AE != 0 || wild.Prefix.IsValid() {
		t.Fatalf("wildcard request = %+v", wild)
	}
}

func TestRFC8966FieldLayoutGolden(t *testing.T) {
	id := RouterID{1, 2, 3, 4, 5, 6, 7, 8}
	addr := mustAddr(t, "192.0.2.2")
	prefix := mustPrefix(t, "10.0.0.0/8")
	cases := []struct {
		name string
		tlv  TLV
		want []byte
	}{
		{
			name: "IHU IPv4",
			tlv:  IHU{AE: AEIPv4, RxCost: 256, Interval: 100, Address: addr},
			want: []byte{TypeIHU, 10, 1, 0, 1, 0, 0, 100, 192, 0, 2, 2},
		},
		{
			name: "NextHop IPv4",
			tlv:  NextHopTLV{AE: AEIPv4, NextHop: addr},
			want: []byte{TypeNextHop, 6, 1, 0, 192, 0, 2, 2},
		},
		{
			name: "Update IPv4",
			tlv: Update{
				AE: AEIPv4, Flags: UpdatePrefixFlag, Prefix: prefix,
				Interval: 100, SeqNo: 7, Metric: 10,
			},
			want: []byte{TypeUpdate, 11, 1, 0x80, 8, 0, 0, 100, 0, 7, 0, 10, 10},
		},
		{
			name: "RouteRequest IPv6",
			tlv:  RouteRequest{AE: AEIPv6, Prefix: mustPrefix(t, "2001:db8::/32")},
			want: []byte{TypeRouteRequest, 6, 2, 32, 0x20, 0x01, 0x0d, 0xb8},
		},
		{
			name: "SeqNoRequest IPv6",
			tlv: SeqNoRequest{
				AE: AEIPv6, Prefix: mustPrefix(t, "2001:db8::/32"),
				SeqNo: 100, HopCount: 8, RouterID: id,
			},
			want: []byte{
				TypeSeqNoRequest, 18, 2, 32, 0, 100, 8, 0,
				1, 2, 3, 4, 5, 6, 7, 8,
				0x20, 0x01, 0x0d, 0xb8,
			},
		},
		{
			name: "AckRequest",
			tlv:  AckRequest{Opaque: 0x1234, Interval: 20},
			want: []byte{TypeAckRequest, 4, 0x12, 0x34, 0, 20},
		},
		{
			name: "Ack",
			tlv:  Ack{Opaque: 0x1234},
			want: []byte{TypeAck, 2, 0x12, 0x34},
		},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			wire, err := Encode(&Packet{TLVs: []TLV{
				RouterIDTLV{RouterID: id},
				tc.tlv,
			}})
			if err != nil {
				t.Fatalf("encode: %v", err)
			}
			if got := wire[14:]; !bytes.Equal(got, tc.want) {
				t.Fatalf("wire = %x, want %x", got, tc.want)
			}
		})
	}
}

func TestLinkLocalNextHopUsesEightOctetInterfaceID(t *testing.T) {
	linkLocal := mustAddr(t, "fe80::1234:5678:9abc:def0")
	p := &Packet{TLVs: []TLV{NextHopTLV{AE: AELinkLocalIPv6, NextHop: linkLocal}}}
	wire, err := Encode(p)
	if err != nil {
		t.Fatalf("encode: %v", err)
	}
	if got, want := len(wire), HeaderSize+2+10; got != want {
		t.Fatalf("packet length = %d, want %d", got, want)
	}
	decoded, err := Decode(wire)
	if err != nil {
		t.Fatalf("decode: %v", err)
	}
	nh := decoded.TLVs[0].(NextHopTLV)
	if nh.NextHop != linkLocal {
		t.Fatalf("link-local next hop = %s, want %s", nh.NextHop, linkLocal)
	}
}

func TestUpdateRouterIDFlagDerivesLowIPv6Octets(t *testing.T) {
	prefix := mustPrefix(t, "2001:db8::1234:5678:9abc:def0/128")
	id, ok := RouterIDFromAddr(prefix.Addr())
	if !ok {
		t.Fatal("failed to derive test router-id")
	}
	packet := &Packet{TLVs: []TLV{Update{
		AE:       AEIPv6,
		Flags:    UpdatePrefixFlag | UpdateRouterIDFlag,
		Prefix:   prefix,
		Interval: 100,
		SeqNo:    3,
		Metric:   1,
		RouterID: id,
	}}}
	wire, err := Encode(packet)
	if err != nil {
		t.Fatalf("encode: %v", err)
	}
	decoded, err := Decode(wire)
	if err != nil {
		t.Fatalf("decode: %v", err)
	}
	up := decoded.TLVs[0].(Update)
	if !up.HasRouterID || up.RouterID != id {
		t.Fatalf("derived router-id = %v/%v, want %v", up.RouterID, up.HasRouterID, id)
	}
}

func TestDecodeRejectsMalformedHeaders(t *testing.T) {
	if _, err := Decode([]byte{41, Version, 0, 0}); err == nil {
		t.Fatal("bad magic accepted")
	}
	if _, err := Decode([]byte{Magic, 3, 0, 0}); err == nil {
		t.Fatal("bad version accepted")
	}
	if _, err := Decode([]byte{Magic, Version, 0, 4}); err == nil {
		t.Fatal("truncated body accepted")
	}
	if _, err := Decode([]byte{Magic, Version, 0, 2, TypeHello, 6}); err == nil {
		t.Fatal("truncated Hello accepted")
	}
}
