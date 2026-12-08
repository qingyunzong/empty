package mqtt5

import (
	"errors"
	"reflect"
	"testing"
)

func TestStreamReset(t *testing.T) {
	dec := NewStreamDecoder()
	if err := dec.Feed([]byte{0xC0, 0x00, 0xC0}); err != nil {
		t.Fatal(err)
	}
	p, err := dec.Next()
	if err != nil {
		t.Fatal(err)
	}
	if p.Type() != TypePingReq {
		t.Fatalf("got %s", p.Type())
	}
	if dec.Buffered() != 1 {
		t.Fatalf("buffered %d", dec.Buffered())
	}
	dec.Reset()
	if dec.Buffered() != 0 {
		t.Fatalf("reset left %d bytes", dec.Buffered())
	}
	if _, err := dec.Next(); !errors.Is(err, ErrTruncated) {
		t.Fatalf("got %v", err)
	}
}

func TestMaxRemainingLengthBoundary(t *testing.T) {
	// Largest legal remaining length: 268435455 encoded as FF FF FF 7F.
	// We cannot allocate that body, so assert the VBI itself decodes and
	// that a truncated frame reports CodeTruncated, not a VBI error.
	head := []byte{0xC0, 0xFF, 0xFF, 0xFF, 0x7F}
	rem, n, err := decodeVBI(head[1:])
	if err != nil {
		t.Fatal(err)
	}
	if rem != MaxVBI || n != 4 {
		t.Fatalf("rem=%d n=%d", rem, n)
	}
	if _, _, err := Decode(head); ErrorCode(err) != CodeTruncated {
		t.Fatalf("got %v", err)
	}

	// A 5th continuation byte is always a hard error, even mid-stream.
	bad := []byte{0xC0, 0xFF, 0xFF, 0xFF, 0x80, 0x00}
	if _, _, err := Decode(bad); ErrorCode(err) != CodeFiveByteVBI {
		t.Fatalf("got %v", err)
	}
	dec := NewStreamDecoder()
	for i := 0; i < len(bad); i++ {
		err := dec.Feed(bad[i : i+1])
		if err != nil {
			if ErrorCode(err) != CodeFiveByteVBI {
				t.Fatalf("feed got %v", err)
			}
			return
		}
		_, nerr := dec.Next()
		if nerr != nil && ErrorCode(nerr) != CodeTruncated {
			if ErrorCode(nerr) != CodeFiveByteVBI {
				t.Fatalf("next got %v", nerr)
			}
			return
		}
	}
	t.Fatal("expected five-byte VBI error in stream mode")
}

func TestLargeVBIEncodingRejected(t *testing.T) {
	if _, err := appendVBI(nil, MaxVBI+1); err == nil {
		t.Fatal("expected out-of-range error")
	}
	// MaxVBI round trips through 4 minimal bytes.
	b, err := appendVBI(nil, MaxVBI)
	if err != nil {
		t.Fatal(err)
	}
	if len(b) != 4 {
		t.Fatalf("len=%d", len(b))
	}
	v, n, err := decodeVBI(b)
	if err != nil || v != MaxVBI || n != 4 {
		t.Fatalf("v=%d n=%d err=%v", v, n, err)
	}
}

func TestUTF8ValidSequencesAccepted(t *testing.T) {
	// Two-octet, three-octet (non-surrogate) and four-octet code points.
	topic := "café/界/😀"
	body := append(strField(topic), 0x00) // topic followed by empty property length
	w := pubFrame(0, body)
	p, _, err := Decode(w)
	if err != nil {
		t.Fatal(err)
	}
	if p.Publish.Topic != topic {
		t.Fatalf("topic=%q", p.Publish.Topic)
	}
}

func TestAllPropertiesRoundTrip(t *testing.T) {
	// CONNACK permits the broadest property set; exercise every field.
	p := &Packet{
		Header: FixedHeader{Type: TypeConnAck},
		ConnAck: &ConnAck{
			ReasonCode: ReasonSuccess,
			Properties: &Properties{
				SessionExpiryInterval:           u32p(120),
				AssignedClientIdentifier:        strp("id-7"),
				ServerKeepAlive:                 u16p(90),
				AuthenticationMethod:            strp("PLAIN"),
				AuthenticationData:              []byte("secret"),
				ResponseInformation:             strp("resp"),
				ServerReference:                 strp("srv:8883"),
				ReasonString:                    strp("because"),
				ReceiveMaximum:                  u16p(256),
				TopicAliasMaximum:               u16p(64),
				MaximumQoS:                      u8p(1),
				RetainAvailable:                 u8p(1),
				MaximumPacketSize:               u32p(1 << 22),
				WildcardSubscriptionAvailable:   u8p(1),
				SubscriptionIdentifierAvailable: u8p(0),
				SharedSubscriptionAvailable:     u8p(1),
				UserProperty: []UserProperty{
					{Key: "region", Value: "cn"},
					{Key: "zone", Value: "a"},
				},
			},
		},
	}
	wire, err := p.Encode(nil)
	if err != nil {
		t.Fatal(err)
	}
	got, n, err := Decode(wire)
	if err != nil {
		t.Fatal(err)
	}
	if n != len(wire) {
		t.Fatalf("consumed %d of %d", n, len(wire))
	}
	if !reflect.DeepEqual(got, p) {
		t.Fatalf("full property round trip mismatch\n%#v\n%#v", got.ConnAck.Properties, p.ConnAck.Properties)
	}
}
