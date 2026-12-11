package hsrpv2

import (
	"bytes"
	"errors"
	"net/netip"
	"sync"
	"testing"
)

// TestEveryFragment never panics and only succeeds at the exact full length:
// every truncated prefix of a valid message must be rejected.
func TestEveryFragmentIsRejected(t *testing.T) {
	t.Parallel()

	base, err := Marshal(validV4Message(t))
	if err != nil {
		t.Fatal(err)
	}
	for n := 0; n < len(base); n++ {
		decoded, err := Unmarshal(base[:n])
		if err == nil {
			t.Fatalf("prefix of length %d accepted, full length is %d", n, len(base))
		}
		if decoded != nil {
			t.Fatalf("rejected prefix length %d returned a non-nil message", n)
		}
	}

	// Extensions beyond the TLV chain close must not be silently dropped.
	extended := append(clone(base), 1)
	if _, err := Unmarshal(extended); !errors.Is(err, ErrTLVTruncated) {
		t.Fatalf("trailing byte error = %v, want %v", err, ErrTLVTruncated)
	}
}

// TestConcurrentAccess hammers Marshal/Unmarshal from many goroutines. The
// package keeps no mutable state, so every iteration must produce identical
// bytes and round trip cleanly. Run with -race to verify the guarantee.
func TestConcurrentAccess(t *testing.T) {
	t.Parallel()

	msg := validV4Message(t)
	auth, err := NewTextAuthTLV("secret")
	if err != nil {
		t.Fatal(err)
	}
	msg.Auth = auth

	want, err := Marshal(msg)
	if err != nil {
		t.Fatal(err)
	}

	const goroutines = 32
	const iterations = 200
	var wg sync.WaitGroup
	errCh := make(chan error, goroutines)

	for i := 0; i < goroutines; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for j := 0; j < iterations; j++ {
				wire, err := Marshal(msg)
				if err != nil {
					errCh <- err
					return
				}
				if !bytes.Equal(wire, want) {
					errCh <- errors.New("concurrent marshal produced different bytes")
					return
				}
				decoded, err := Unmarshal(wire)
				if err != nil {
					errCh <- err
					return
				}
				again, err := Marshal(decoded)
				if err != nil {
					errCh <- err
					return
				}
				if !bytes.Equal(again, want) {
					errCh <- errors.New("concurrent round trip drifted")
					return
				}
			}
		}()
	}
	wg.Wait()
	close(errCh)
	for err := range errCh {
		t.Fatal(err)
	}
}

// TestMarshalRejections covers the same semantic guards on the encode path so
// an invalid struct can never be serialized.
func TestMarshalRejections(t *testing.T) {
	t.Parallel()

	tests := []struct {
		name string
		edit func(t *testing.T, msg *Message)
		want error
	}{
		{
			name: "nil_message",
			edit: func(t *testing.T, msg *Message) { /* leave nil */ },
			want: ErrNilMessage,
		},
		{
			name: "bad_opcode",
			edit: func(t *testing.T, msg *Message) { msg.Header.Opcode = 9 },
			want: ErrUnknownOpcode,
		},
		{
			name: "bad_state",
			edit: func(t *testing.T, msg *Message) { msg.Header.State = 3 },
			want: ErrUnknownState,
		},
		{
			name: "group_too_large",
			edit: func(t *testing.T, msg *Message) { msg.Header.GroupID = maxGroupID + 1 },
			want: ErrInvalidGroup,
		},
		{
			name: "bad_ip_version",
			edit: func(t *testing.T, msg *Message) { msg.Header.IPVersion = 7 },
			want: ErrIPVersion,
		},
		{
			name: "zero_timer",
			edit: func(t *testing.T, msg *Message) { msg.GroupState.HelloTime = 0 },
			want: ErrZeroTimer,
		},
		{
			name: "timer_order",
			edit: func(t *testing.T, msg *Message) { msg.GroupState.HoldTime = msg.GroupState.HelloTime },
			want: ErrTimerOrder,
		},
		{
			name: "address_family",
			edit: func(t *testing.T, msg *Message) {
				msg.Header.IPVersion = IPv6
			},
			want: ErrAddressFamily,
		},
	}

	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			t.Parallel()
			var msg *Message
			if tc.name != "nil_message" {
				msg = validV4Message(t)
				tc.edit(t, msg)
			}
			if _, err := Marshal(msg); !errors.Is(err, tc.want) {
				t.Fatalf("Marshal error = %v, want %v", err, tc.want)
			}
		})
	}
}

func TestNewTextAuthTLVRejectsOversize(t *testing.T) {
	t.Parallel()
	if _, err := NewTextAuthTLV("012345678"); !errors.Is(err, ErrTextAuthLength) {
		t.Fatalf("error = %v, want %v", err, ErrTextAuthLength)
	}
	tlv, err := NewTextAuthTLV("cisco")
	if err != nil {
		t.Fatal(err)
	}
	if got := tlv.Password(); got != "cisco" {
		t.Fatalf("password = %q, want %q", got, "cisco")
	}
}

type fakeAuth struct{}

func (fakeAuth) tlvType() uint8                { return 255 }
func (fakeAuth) validate() error               { return nil }
func (fakeAuth) appendValue(buf []byte) []byte { return buf }

func TestMarshalRejectsInvalidAuthInterface(t *testing.T) {
	t.Parallel()

	var nilText *TextAuthTLV
	msg := validV4Message(t)
	msg.Auth = nilText
	if _, err := Marshal(msg); !errors.Is(err, ErrNilAuth) {
		t.Fatalf("typed nil auth error = %v, want %v", err, ErrNilAuth)
	}

	msg.Auth = fakeAuth{}
	if _, err := Marshal(msg); !errors.Is(err, ErrUnknownTLVType) {
		t.Fatalf("unknown auth error = %v, want %v", err, ErrUnknownTLVType)
	}
}

// FuzzUnmarshal must never panic; any accepted input must re-marshal to the
// exact same bytes, proving no malformed TLV chain can be normalized.
func FuzzUnmarshal(f *testing.F) {
	base, err := Marshal(fuzzSeedMessage(f))
	if err != nil {
		f.Fatal(err)
	}
	f.Add(base)
	f.Add(base[:HeaderLength])
	f.Add([]byte{})

	f.Fuzz(func(t *testing.T, wire []byte) {
		msg, err := Unmarshal(wire)
		if err != nil {
			if msg != nil {
				t.Fatal("rejected input returned a non-nil message")
			}
			return
		}
		roundTrip, err := Marshal(msg)
		if err != nil {
			t.Fatalf("accepted input failed re-marshal: %v", err)
		}
		if !bytes.Equal(roundTrip, wire) {
			t.Fatalf("accepted input not stable under round trip\n input: %x\n output: %x", wire, roundTrip)
		}
	})
}

func fuzzSeedMessage(f *testing.F) *Message {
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
	active, err := netip.ParseAddr("192.0.2.1")
	if err != nil {
		f.Fatal(err)
	}
	standby, err := netip.ParseAddr("192.0.2.2")
	if err != nil {
		f.Fatal(err)
	}
	msg.GroupState.SetActiveAddr(active)
	msg.GroupState.SetStandbyAddr(standby)
	return msg
}
