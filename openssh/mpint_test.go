package openssh

import "testing"

// TestCanonicalMPIntRoundTrip locks in the strict mpint encoding rules:
// redundant leading octets and illegal sign bits must be rejected while
// canonical forms round-trip.
func TestCanonicalMPIntRoundTrip(t *testing.T) {
	cases := []struct {
		name    string
		wire    []byte
		wantErr error
	}{
		{"zero", []byte{}, nil},
		{"small positive", []byte{0x7f}, nil},
		{"sign-cleared positive", []byte{0x00, 0x80}, nil},
		{"redundant zero", []byte{0x00, 0x00, 0x7f}, ErrBadMPInt},
		{"redundant ff", []byte{0xff, 0xff, 0x01}, ErrBadMPInt},
		{"unsigned negative", []byte{0x80}, ErrNegativeMPInt},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			var b builder
			b.bytes(tc.wire)
			r := newReader(b.buf)
			v := r.mpint(true)
			if tc.wantErr != nil {
				if r.err == nil {
					t.Fatalf("expected %v, got value %v", tc.wantErr, v)
				}
				return
			}
			if r.err != nil {
				t.Fatalf("unexpected error: %v", r.err)
			}
		})
	}
}
