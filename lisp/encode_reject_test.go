package lisp

import (
	"net"
	"testing"
)

func TestMarshalRejectsInvalidInput(t *testing.T) {
	cases := []struct {
		name string
		msg  Message
		kind ErrorKind
	}{
		{
			name: "nil message",
			msg:  nil,
			kind: KindBadHeader,
		},
		{
			name: "bad locator AFI",
			msg: &MapReply{Records: []MapRecord{{
				EIDAFI: AFIIPv4, EID: ip4(1, 2, 3, 0), MaskLen: 24,
				LocatorCount: 1,
				Locators:     []Locator{{AFI: AFI(9), Addr: ip4(1, 1, 1, 1)}},
			}}},
			kind: KindBadAFI,
		},
		{
			name: "locator count mismatch",
			msg: &MapReply{Records: []MapRecord{{
				EIDAFI: AFIIPv4, EID: ip4(1, 2, 3, 0), MaskLen: 24,
				LocatorCount: 2,
				Locators:     []Locator{{AFI: AFIIPv4, Addr: ip4(1, 1, 1, 1)}},
			}}},
			kind: KindBadCount,
		},
		{
			name: "embedded data missing",
			msg: func() Message {
				r := sampleMapRequest(1)
				r.MapDataPresent = true
				r.MapReply = nil
				return r
			}(),
			kind: KindBadFlags,
		},
		{
			name: "ecm family mismatch",
			msg: &EncapsulatedControl{
				SrcIP: ip4(1, 1, 1, 1),
				DstIP: net.ParseIP("2001:db8::1"),
				Inner: sampleReply(),
			},
			kind: KindBadAFI,
		},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			_, err := Marshal(tc.msg)
			if err == nil {
				t.Fatal("marshal unexpectedly succeeded")
			}
			fe, ok := err.(*FrameError)
			if !ok || fe.Kind != tc.kind {
				t.Fatalf("want %v, got %v", tc.kind, err)
			}
		})
	}
}

func TestErrorStringAndKind(t *testing.T) {
	for k := KindUnknownMessageType; k <= KindTrailingBytes; k++ {
		if k.String() == "unknown error" {
			t.Fatalf("kind %d has no string mapping", k)
		}
	}
	fe := &FrameError{Kind: KindBadMask, Detail: "x", Offset: 9}
	if fe.Error() == "" {
		t.Fatal("empty error text")
	}
	if TypeMapRequest.String() != "Map-Request" {
		t.Fatal("type string mismatch")
	}
	if MessageType(99).String() != "Unknown" {
		t.Fatal("unknown type string mismatch")
	}
}
