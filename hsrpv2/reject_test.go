package hsrpv2

import (
	"encoding/binary"
	"errors"
	"testing"
)

func clone(b []byte) []byte { return append([]byte(nil), b...) }

func TestUnmarshalRejections(t *testing.T) {
	t.Parallel()

	validWire := func(t *testing.T) []byte {
		t.Helper()
		wire, err := Marshal(validV4Message(t))
		if err != nil {
			t.Fatal(err)
		}
		return wire
	}

	gsValueOffset := HeaderLength + tlvHeaderLength

	tests := []struct {
		name   string
		mutate func(t *testing.T, wire []byte) []byte
		want   error
	}{
		{
			name: "short_header",
			mutate: func(t *testing.T, wire []byte) []byte {
				return wire[:HeaderLength-1]
			},
			want: ErrShortMessage,
		},
		{
			name: "empty_input",
			mutate: func(t *testing.T, wire []byte) []byte {
				return nil
			},
			want: ErrShortMessage,
		},
		{
			name: "wrong_version",
			mutate: func(t *testing.T, wire []byte) []byte {
				out := clone(wire)
				out[0] = (1 << 4) | (out[0] & 0x0f)
				return out
			},
			want: ErrVersion,
		},
		{
			name: "unknown_opcode",
			mutate: func(t *testing.T, wire []byte) []byte {
				out := clone(wire)
				out[0] = (Version2 << 4) | 3
				return out
			},
			want: ErrUnknownOpcode,
		},
		{
			name: "unknown_state",
			mutate: func(t *testing.T, wire []byte) []byte {
				out := clone(wire)
				out[1] = 7
				return out
			},
			want: ErrUnknownState,
		},
		{
			name: "group_too_large",
			mutate: func(t *testing.T, wire []byte) []byte {
				out := clone(wire)
				binary.BigEndian.PutUint16(out[2:4], maxGroupID+1)
				return out
			},
			want: ErrInvalidGroup,
		},
		{
			name: "ip_version_bad_identifier",
			mutate: func(t *testing.T, wire []byte) []byte {
				out := clone(wire)
				out[5] = 5
				return out
			},
			want: ErrIPVersion,
		},
		{
			name: "ip_version_6_but_v4_address",
			mutate: func(t *testing.T, wire []byte) []byte {
				out := clone(wire)
				out[5] = IPv6
				return out
			},
			want: ErrAddressFamily,
		},
		{
			name: "ip_version_4_but_v6_address",
			mutate: func(t *testing.T, wire []byte) []byte {
				out := clone(wire)
				copy(out[gsValueOffset:gsValueOffset+16],
					mustAddr(t, "2001:db8::9").AsSlice())
				return out
			},
			want: ErrAddressFamily,
		},
		{
			name: "reserved_nonzero",
			mutate: func(t *testing.T, wire []byte) []byte {
				out := clone(wire)
				out[7] = 1
				return out
			},
			want: ErrReservedField,
		},
		{
			name: "zero_tlv_length",
			mutate: func(t *testing.T, wire []byte) []byte {
				out := clone(wire)
				out[HeaderLength+1] = 0
				return out
			},
			want: ErrZeroTLVLength,
		},
		{
			name: "group_state_wrong_length",
			mutate: func(t *testing.T, wire []byte) []byte {
				out := clone(wire)
				out[HeaderLength+1] = 39
				return out
			},
			want: ErrGroupStateLength,
		},
		{
			name: "group_state_oversized_length",
			mutate: func(t *testing.T, wire []byte) []byte {
				out := clone(wire)
				out[HeaderLength+1] = 41
				return out
			},
			want: ErrTLVTruncated,
		},
		{
			name: "missing_group_state",
			mutate: func(t *testing.T, wire []byte) []byte {
				out := make([]byte, HeaderLength+tlvHeaderLength+TextAuthTLVLength)
				copy(out, wire[:HeaderLength])
				out[HeaderLength] = TextAuthTLVType
				out[HeaderLength+1] = TextAuthTLVLength
				return out
			},
			want: ErrMissingGroupState,
		},
		{
			name: "duplicate_group_state",
			mutate: func(t *testing.T, wire []byte) []byte {
				tlv := wire[HeaderLength:]
				return append(clone(wire), tlv...)
			},
			want: ErrDuplicateTLV,
		},
		{
			name: "unknown_tlv_type",
			mutate: func(t *testing.T, wire []byte) []byte {
				out := make([]byte, 0, len(wire)+tlvHeaderLength+4)
				out = append(out, wire...)
				out = append(out, 99, 4, 1, 2, 3, 4)
				return out
			},
			want: ErrUnknownTLVType,
		},
		{
			name: "trailing_bytes_after_tlv_chain",
			mutate: func(t *testing.T, wire []byte) []byte {
				return append(clone(wire), 0xab)
			},
			want: ErrTLVTruncated,
		},
		{
			name: "stray_tlv_header_byte",
			mutate: func(t *testing.T, wire []byte) []byte {
				return append(clone(wire), GroupStateTLVType)
			},
			want: ErrTLVTruncated,
		},
		{
			name: "text_auth_wrong_length",
			mutate: func(t *testing.T, wire []byte) []byte {
				out := append(clone(wire), TextAuthTLVType, 7)
				out = append(out, 1, 2, 3, 4, 5, 6, 7)
				return out
			},
			want: ErrTextAuthLength,
		},
		{
			name: "md5_auth_wrong_length",
			mutate: func(t *testing.T, wire []byte) []byte {
				out := make([]byte, 0, len(wire)+tlvHeaderLength+25)
				out = append(out, wire...)
				out = append(out, MD5AuthTLVType, 25)
				out = append(out, make([]byte, 25)...)
				return out
			},
			want: ErrMD5AuthLength,
		},
		{
			name: "md5_reserved_padding",
			mutate: func(t *testing.T, wire []byte) []byte {
				out := make([]byte, 0, len(wire)+tlvHeaderLength+MD5AuthTLVLength)
				out = append(out, wire...)
				out = append(out, MD5AuthTLVType, MD5AuthTLVLength)
				value := make([]byte, MD5AuthTLVLength)
				value[MD5AuthTLVLength-1] = 0xff
				out = append(out, value...)
				return out
			},
			want: ErrMD5Padding,
		},
		{
			name: "conflicting_auth_tlvs",
			mutate: func(t *testing.T, wire []byte) []byte {
				out := make([]byte, 0, len(wire)+2*tlvHeaderLength+TextAuthTLVLength+MD5AuthTLVLength)
				out = append(out, wire...)
				out = append(out, TextAuthTLVType, TextAuthTLVLength)
				out = append(out, make([]byte, TextAuthTLVLength)...)
				out = append(out, MD5AuthTLVType, MD5AuthTLVLength)
				out = append(out, make([]byte, MD5AuthTLVLength)...)
				return out
			},
			want: ErrConflictingAuth,
		},
		{
			name: "zero_hello_time",
			mutate: func(t *testing.T, wire []byte) []byte {
				out := clone(wire)
				binary.BigEndian.PutUint32(out[gsValueOffset+32:gsValueOffset+36], 0)
				return out
			},
			want: ErrZeroTimer,
		},
		{
			name: "zero_hold_time",
			mutate: func(t *testing.T, wire []byte) []byte {
				out := clone(wire)
				binary.BigEndian.PutUint32(out[gsValueOffset+36:gsValueOffset+40], 0)
				return out
			},
			want: ErrZeroTimer,
		},
		{
			name: "hold_equals_hello",
			mutate: func(t *testing.T, wire []byte) []byte {
				out := clone(wire)
				binary.BigEndian.PutUint32(out[gsValueOffset+36:gsValueOffset+40], 3000)
				return out
			},
			want: ErrTimerOrder,
		},
		{
			name: "hold_smaller_than_hello",
			mutate: func(t *testing.T, wire []byte) []byte {
				out := clone(wire)
				binary.BigEndian.PutUint32(out[gsValueOffset+36:gsValueOffset+40], 2999)
				return out
			},
			want: ErrTimerOrder,
		},
	}

	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			t.Parallel()
			wire := tc.mutate(t, validWire(t))
			_, err := Unmarshal(wire)
			if !errors.Is(err, tc.want) {
				t.Fatalf("Unmarshal error = %v, want %v", err, tc.want)
			}
		})
	}
}
