package smbd

import (
	"bytes"
	"encoding/binary"
	"errors"
	"reflect"
	"testing"
)

func validRequest() *NegotiateRequest {
	return &NegotiateRequest{
		MinVersion:        Version0xFF,
		MaxVersion:        Version1,
		CreditsRequested:  10,
		PreferredSendSize: 65536,
		MaxReceiveSize:    1 << 20,
		MaxFragmentedSize: 128 << 10,
	}
}

func validResponse() *NegotiateResponse {
	return &NegotiateResponse{
		MinVersion:        Version0xFF,
		MaxVersion:        Version1,
		NegotiatedVersion: Version1,
		CreditsRequested:  10,
		CreditsGranted:    8,
		Status:            0,
		MaxReadWriteSize:  1 << 20,
		PreferredSendSize: 65536,
		MaxReceiveSize:    1 << 20,
		MaxFragmentedSize: 128 << 10,
	}
}

func validTransfer(payload []byte) *DataTransfer {
	dt := &DataTransfer{
		CreditsRequested: 4,
		CreditsGranted:   2,
		Flags:            FlagResponseRequested,
		Data:             payload,
	}
	if len(payload) > 0 {
		dt.DataOffset = HeaderSize
		dt.DataLength = uint32(len(payload))
	}
	return dt
}

func decodeAll(t *testing.T, role Role, stream []byte) []Frame {
	t.Helper()
	d := NewDecoder(role)
	frames, err := d.Feed(stream)
	if err != nil {
		t.Fatalf("Feed: %v", err)
	}
	if err := d.Close(); err != nil {
		t.Fatalf("Close: %v", err)
	}
	return frames
}

func TestRoundTripNegotiateRequest(t *testing.T) {
	want := []Frame{validRequest(), validTransfer([]byte("hello")), validTransfer(nil)}
	var stream []byte
	for _, f := range want {
		b, err := Marshal(f)
		if err != nil {
			t.Fatalf("Marshal: %v", err)
		}
		stream = append(stream, b...)
	}
	got := decodeAll(t, RoleInitiator, stream)
	if !reflect.DeepEqual(got, want) {
		t.Fatalf("round trip mismatch:\n got %#v\nwant %#v", got, want)
	}
}

func TestRoundTripNegotiateResponse(t *testing.T) {
	want := []Frame{validResponse(), validTransfer(bytes.Repeat([]byte{0xab}, 1000))}
	var stream []byte
	for _, f := range want {
		b, err := Marshal(f)
		if err != nil {
			t.Fatalf("Marshal: %v", err)
		}
		stream = append(stream, b...)
	}
	got := decodeAll(t, RoleAcceptor, stream)
	if !reflect.DeepEqual(got, want) {
		t.Fatalf("round trip mismatch:\n got %#v\nwant %#v", got, want)
	}
}

func TestRoundTripPreservesExplicitDataOffset(t *testing.T) {
	orig := validTransfer([]byte("padded"))
	orig.DataOffset = 64
	b, err := Marshal(orig)
	if err != nil {
		t.Fatalf("Marshal: %v", err)
	}
	if len(b) != 64+len("padded") {
		t.Fatalf("encoded length = %d, want %d", len(b), 64+len("padded"))
	}
	frames := decodeAll(t, RoleInitiator, append(mustMarshal(t, validRequest()), b...))
	dt := frames[1].(*DataTransfer)
	if dt.DataOffset != 64 || string(dt.Data) != "padded" {
		t.Fatalf("decoded = %+v", dt)
	}
}

func mustMarshal(t testing.TB, f Frame) []byte {
	t.Helper()
	b, err := Marshal(f)
	if err != nil {
		t.Fatalf("Marshal: %v", err)
	}
	return b
}

func dataHeader(creditsGranted, flags uint16, remaining, offset, length uint32) []byte {
	var hdr [HeaderSize]byte
	binary.LittleEndian.PutUint16(hdr[0:2], 1)
	binary.LittleEndian.PutUint16(hdr[2:4], creditsGranted)
	binary.LittleEndian.PutUint16(hdr[4:6], flags)
	binary.LittleEndian.PutUint32(hdr[8:12], remaining)
	binary.LittleEndian.PutUint32(hdr[12:16], offset)
	binary.LittleEndian.PutUint32(hdr[16:20], length)
	return hdr[:]
}

func negotiateRequestHeader(minV, maxV uint16) []byte {
	b := mustMarshalNoValidate(validRequest())
	binary.LittleEndian.PutUint16(b[0:2], minV)
	binary.LittleEndian.PutUint16(b[2:4], maxV)
	return b
}

func mustMarshalNoValidate(f Frame) []byte {
	return f.appendTo(nil)
}

func TestMalformedStreamsRejected(t *testing.T) {
	good := mustMarshalNoValidate(validRequest())

	cases := []struct {
		name   string
		role   Role
		stream []byte
		want   error
	}{
		{"zero min version", RoleInitiator, negotiateRequestHeader(0, Version1), ErrVersionRange},
		{"zero max version", RoleInitiator, negotiateRequestHeader(Version1, 0), ErrVersionRange},
		{"inverted range", RoleInitiator, negotiateRequestHeader(Version1, Version0xFF), ErrVersionRange},
		{"unknown version", RoleInitiator, negotiateRequestHeader(0x0200, 0x0200), ErrInvalidVersion},
		{"response negotiated out of range", RoleAcceptor, func() []byte {
			b := mustMarshalNoValidate(validResponse())
			binary.LittleEndian.PutUint16(b[4:6], Version0xFF)
			binary.LittleEndian.PutUint16(b[0:2], Version1)
			return b
		}(), ErrVersionRange},
		{"response unknown negotiated version", RoleAcceptor, func() []byte {
			b := mustMarshalNoValidate(validResponse())
			binary.LittleEndian.PutUint16(b[4:6], 0x7777)
			return b
		}(), ErrInvalidVersion},
		{"data offset below fixed header", RoleInitiator, append(append([]byte{}, good...), dataHeader(1, 0, 0, 23, 4)...), ErrDataOffset},
		{"data offset nonzero with empty payload", RoleInitiator, append(append([]byte{}, good...), dataHeader(1, 0, 0, 24, 0)...), ErrDataOffset},
		{"remaining without payload", RoleInitiator, append(append([]byte{}, good...), dataHeader(1, 0, 100, 0, 0)...), ErrRemainingLength},
		{"zero credits granted", RoleInitiator, append(append([]byte{}, good...), dataHeader(0, 0, 0, 0, 0)...), ErrCredits},
		{"undefined flag bits", RoleInitiator, append(append([]byte{}, good...), dataHeader(1, 0xfffe, 0, 0, 0)...), ErrFlags},
		{"offset plus length overflows", RoleInitiator, append(append([]byte{}, good...), dataHeader(1, 0, 0, 0xfffffff0, 0x1000)...), ErrDataLength},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			d := NewDecoder(tc.role)
			frames, err := d.Feed(tc.stream)
			if !errors.Is(err, tc.want) {
				t.Fatalf("err = %v, want %v", err, tc.want)
			}
			// Sticky failure: further feeds keep returning the same error.
			if _, err2 := d.Feed([]byte{0}); !errors.Is(err2, tc.want) {
				t.Fatalf("sticky err = %v, want %v", err2, tc.want)
			}
			_ = frames
		})
	}
}

func TestTruncatedInputBufferedNotRejected(t *testing.T) {
	stream := append(mustMarshal(t, validRequest()), mustMarshal(t, validTransfer([]byte("partial")))...)
	for _, cut := range []int{1, 7, HeaderSize - 1, HeaderSize, HeaderSize + 5, len(stream) - 1} {
		d := NewDecoder(RoleInitiator)
		if _, err := d.Feed(stream[:cut]); err != nil {
			t.Fatalf("cut=%d: unexpected error %v", cut, err)
		}
		err := d.Close()
		if cut == HeaderSize {
			// Cut lands exactly on the negotiate boundary: clean close.
			if err != nil {
				t.Fatalf("cut=%d: Close err = %v, want nil", cut, err)
			}
			continue
		}
		if !errors.Is(err, ErrTruncated) {
			t.Fatalf("cut=%d: Close err = %v, want ErrTruncated", cut, err)
		}
		// Feeding the remainder to a fresh decoder yields the full sequence.
		d2 := NewDecoder(RoleInitiator)
		if _, err := d2.Feed(stream[:cut]); err != nil {
			t.Fatalf("cut=%d: %v", cut, err)
		}
		rest, err := d2.Feed(stream[cut:])
		if err != nil {
			t.Fatalf("cut=%d: %v", cut, err)
		}
		if len(rest) == 0 {
			t.Fatalf("cut=%d: remainder completed no frame", cut)
		}
	}
}

func TestBufferLimitEnforced(t *testing.T) {
	d := NewDecoder(RoleInitiator, WithMaxBuffer(64))
	if _, err := d.Feed(make([]byte, 65)); !errors.Is(err, ErrBufferOverflow) {
		t.Fatalf("err = %v, want ErrBufferOverflow", err)
	}

	// A single frame whose declared length can never fit the limit is
	// rejected as soon as its header arrives.
	d2 := NewDecoder(RoleInitiator, WithMaxBuffer(128))
	if _, err := d2.Feed(mustMarshal(t, validRequest())); err != nil {
		t.Fatalf("negotiate: %v", err)
	}
	hdr := dataHeader(1, 0, 0, HeaderSize, 4096)
	if _, err := d2.Feed(hdr); !errors.Is(err, ErrBufferOverflow) {
		t.Fatalf("err = %v, want ErrBufferOverflow", err)
	}

	// Default limit is 4 MiB.
	d3 := NewDecoder(RoleInitiator)
	if d3.maxBuf != DefaultMaxBuffer || DefaultMaxBuffer > 4<<20 {
		t.Fatalf("default max buffer = %d", d3.maxBuf)
	}
}

func TestEncodeRejectsInvalidFrames(t *testing.T) {
	bad := []Frame{
		&NegotiateRequest{MinVersion: Version1, MaxVersion: Version0xFF},
		&NegotiateRequest{MinVersion: 0, MaxVersion: Version1},
		&NegotiateResponse{MinVersion: Version1, MaxVersion: Version1, NegotiatedVersion: Version0xFF},
		&DataTransfer{CreditsGranted: 0},
		&DataTransfer{CreditsGranted: 1, Flags: 0x8000},
		&DataTransfer{CreditsGranted: 1, RemainingDataLength: 5},
		&DataTransfer{CreditsGranted: 1, DataOffset: 8, Data: []byte("x")},
	}
	for i, f := range bad {
		if _, err := Marshal(f); err == nil {
			t.Fatalf("case %d: Marshal succeeded for %#v", i, f)
		}
	}
}

func TestEncoderWritesValidatedFrames(t *testing.T) {
	var buf bytes.Buffer
	enc := NewEncoder(&buf)
	frames := []Frame{validRequest(), validTransfer([]byte("abc"))}
	for _, f := range frames {
		if err := enc.Encode(f); err != nil {
			t.Fatalf("Encode: %v", err)
		}
	}
	if err := enc.Encode(&DataTransfer{}); !errors.Is(err, ErrCredits) {
		t.Fatalf("Encode invalid: %v", err)
	}
	got := decodeAll(t, RoleInitiator, buf.Bytes())
	if !reflect.DeepEqual(got, frames) {
		t.Fatalf("mismatch:\n got %#v\nwant %#v", got, frames)
	}
}
