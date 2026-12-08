package mqtt5

import (
	"bytes"
	"errors"
	"testing"
)

func TestPreciseErrorCodes(t *testing.T) {
	cases := []struct {
		name string
		wire []byte
		code Code
	}{
		{
			name: "five byte remaining length",
			wire: []byte{0x30, 0x80, 0x80, 0x80, 0x80, 0x00},
			code: CodeFiveByteVBI,
		},
		{
			name: "non minimal remaining length 2 bytes",
			wire: []byte{0x30, 0x80, 0x00},
			code: CodeNonMinimalVBI,
		},
		{
			name: "non minimal remaining length 3 bytes",
			wire: []byte{0x30, 0x80, 0x80, 0x00},
			code: CodeNonMinimalVBI,
		},
		{
			name: "non minimal property length",
			wire: pubFrame(0, append(strField("a"), 0x80, 0x00, 0, 0)),
			code: CodeNonMinimalVBI,
		},
		{
			name: "property length exceeds frame",
			wire: pubFrame(0, append(strField("a"), 0x0A)),
			code: CodePropertyLength,
		},
		{
			name: "truncated packet",
			wire: []byte{0x30, 10, 0, 1, 'a'},
			code: CodeTruncated,
		},
		{
			name: "bad packet type zero",
			wire: []byte{0x00, 0x00},
			code: CodeBadPacketType,
		},
		{
			name: "bad fixed flags ping",
			wire: []byte{0xC1, 0x00},
			code: CodeBadFixedHeaderFlags,
		},
		{
			name: "bad fixed flags subscribe",
			wire: frame(0x80, []byte{0x00, 0x01}),
			code: CodeBadFixedHeaderFlags,
		},
		{
			name: "qos 3 publish",
			wire: pubFrame(0x06, strField("a")),
			code: CodeBadQoS,
		},
		{
			name: "dup on qos 0",
			wire: pubFrame(0x08, strField("a")),
			code: CodeDupOnQoS0,
		},
		{
			name: "null in topic",
			wire: pubFrame(0, []byte{0, 2, 'a', 0x00}),
			code: CodeNullInString,
		},
		{
			name: "surrogate in topic",
			wire: pubFrame(0, []byte{0, 3, 0xED, 0xA0, 0x80}),
			code: CodeSurrogateInString,
		},
		{
			name: "overlong utf8",
			wire: pubFrame(0, []byte{0, 2, 0xC1, 0x81}),
			code: CodeBadUTF8,
		},
		{
			name: "stray continuation byte",
			wire: pubFrame(0, []byte{0, 1, 0x80}),
			code: CodeBadUTF8,
		},
		{
			name: "truncated multibyte utf8",
			wire: pubFrame(0, []byte{0, 2, 0xC2, 0x41}),
			code: CodeBadUTF8,
		},
		{
			name: "code point above 10ffff",
			wire: pubFrame(0, []byte{0, 4, 0xF4, 0x90, 0x80, 0x80}),
			code: CodeBadUTF8,
		},
		{
			name: "empty publish topic",
			wire: pubFrame(0, []byte{0, 0}),
			code: CodeEmptyTopic,
		},
		{
			name: "wildcard publish topic plus",
			wire: pubFrame(0, strField("+")),
			code: CodeWildcardTopic,
		},
		{
			name: "zero packet id qos1",
			wire: pubFrame(0x02, append(strField("a"), 0, 0)),
			code: CodeZeroPacketID,
		},
		{
			name: "duplicate single valued property",
			wire: pubFrame(0, append(append(strField("a"),
				8),
				0, 35, 0, 1,
				0, 35, 0, 1)),
			code: CodeDuplicateProperty,
		},
		{
			name: "unknown property id",
			wire: pubFrame(0, append(append(strField("a"), 4), 0, 99, 0, 0)),
			code: CodeUnknownProperty,
		},
		{
			name: "property not allowed",
			wire: pubFrame(0, append(append(strField("a"), 6), 0, 17, 0, 0, 0, 0)),
			code: CodePropertyNotAllowed,
		},
		{
			name: "bad property value topic alias zero",
			wire: pubFrame(0, append(append(strField("a"), 4), 0, 35, 0, 0)),
			code: CodeBadPropertyValue,
		},
		{
			name: "subscription id zero",
			wire: pubFrame(0, append(append(strField("a"), 4), 0, 11, 0, 0)),
			code: CodeBadPropertyValue,
		},
		{
			name: "connect bad protocol name",
			wire: connectLike(func(b *bytes.Buffer) {
				b.Write([]byte{0, 4, 'M', 'Q', 'T', 'X', 5, 0, 0, 0})
			}),
			code: CodeBadProtocolName,
		},
		{
			name: "connect bad protocol level",
			wire: connectLike(func(b *bytes.Buffer) {
				b.Write([]byte{0, 4, 'M', 'Q', 'T', 'T', 4, 0, 0, 0})
			}),
			code: CodeBadProtocolLevel,
		},
		{
			name: "connect reserved flag",
			wire: connectLike(func(b *bytes.Buffer) {
				b.Write([]byte{0, 4, 'M', 'Q', 'T', 'T', 5, 1, 0, 0})
			}),
			code: CodeBadConnectFlags,
		},
		{
			name: "connect will qoS without will flag",
			wire: connectLike(func(b *bytes.Buffer) {
				b.Write([]byte{0, 4, 'M', 'Q', 'T', 'T', 5, 0x18, 0, 0})
			}),
			code: CodeBadConnectFlags,
		},
		{
			name: "subscribe bad options reserved bits",
			wire: frame(0x82, []byte{
				0, 1, // packet id
				0,               // property length
				0, 1, 'a', 0x80, // filter + opts with reserved bit 7
			}),
			code: CodeBadSubscribeOptions,
		},
		{
			name: "subscribe retain handling 3",
			wire: frame(0x82, []byte{
				0, 1,
				0,
				0, 1, 'a', 0x30,
			}),
			code: CodeBadRetainHandling,
		},
		{
			name: "empty subscribe list",
			wire: frame(0x82, []byte{0, 1, 0}),
			code: CodeEmptySubscribeList,
		},
		{
			name: "bad suback reason code",
			wire: frame(0x90, []byte{0, 1, 0, 0x05}),
			code: CodeBadReasonCode,
		},
		{
			name: "bad auth reason code",
			wire: frame(0xF0, []byte{0x80, 0}),
			code: CodeBadReasonCode,
		},
		{
			name: "ping with body",
			wire: []byte{0xC0, 0x01, 0x00},
			code: CodeInvalidPacket,
		},
		{
			name: "trailing data after ack",
			// PUBACK with id 1 and stray byte beyond declared frame is fine
			// for Decode (frame bounded); emulate via malformed CONNACK flags.
			wire: frame(0x20, []byte{0x02, 0x00, 0}),
			code: CodeBadAckFlags,
		},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			_, _, err := Decode(tc.wire)
			if err == nil {
				t.Fatalf("expected error code %v, got success", tc.code)
			}
			if got := ErrorCode(err); got != tc.code {
				t.Fatalf("code: got %v (%s), want %v; err=%v", got, got, tc.code, err)
			}
			var pe *Error
			if !errors.As(err, &pe) {
				t.Fatalf("error is not *Error: %T", err)
			}
			if pe.Reason == 0 && tc.code != CodeNone {
				t.Fatalf("missing wire reason code")
			}
		})
	}
}

func TestSentinelErrorsIs(t *testing.T) {
	_, _, err := Decode([]byte{0x30, 0x80, 0x00})
	if !errors.Is(err, ErrNonMinimalVBI) {
		t.Fatalf("errors.Is failed for non-minimal VBI: %v", err)
	}
	_, _, err = Decode(nil)
	if !errors.Is(err, ErrTruncated) {
		t.Fatalf("errors.Is failed for truncated: %v", err)
	}
}

func TestMaxPacketSizeEnforced(t *testing.T) {
	dec := NewStreamDecoderWithLimit(4)
	// PUBLISH with remaining length 10 exceeds the limit.
	err := dec.Feed([]byte{0x30, 10, 0})
	if ErrorCode(err) != CodePacketTooLarge {
		t.Fatalf("got %v, want CodePacketTooLarge", err)
	}
}
