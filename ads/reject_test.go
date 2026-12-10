package ads

import (
	"bytes"
	"errors"
	"testing"
)

func TestRejectOversizedDeclarations(t *testing.T) {
	const limit = 64

	f := &Frame{
		TCPCommand: CmdAMSCommand,
		Target:     sampleTarget(),
		Source:     sampleSource(),
		Payload:    &ReadRequest{IndexGroup: 1, IndexOffset: 2, Length: 1 << 20},
	}
	raw, err := f.MarshalBinaryWithLimit(0)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := UnmarshalFrameWithLimit(raw, limit); !errors.Is(err, ErrTooLarge) {
		t.Fatalf("read length cap: got %v", err)
	}

	resp := &Frame{
		TCPCommand: CmdAMSCommand,
		Target:     sampleTarget(),
		Source:     sampleSource(),
		StateFlags: FlagResponse,
		Payload:    &ReadResponse{Result: 0, Data: []byte{1, 2}},
	}
	raw, err = resp.MarshalBinary()
	if err != nil {
		t.Fatal(err)
	}
	le.PutUint32(raw[adsBodyOffset+4:], 1<<28)
	if _, err := UnmarshalFrame(raw); !errors.Is(err, ErrTruncated) &&
		!errors.Is(err, ErrTooLarge) {
		t.Fatalf("bogus response length: got %v", err)
	}

	// Outer envelope itself beyond the limit.
	big := &Frame{
		TCPCommand: CmdAMSCommand,
		Target:     sampleTarget(),
		Source:     sampleSource(),
		Payload:    &WriteRequest{Data: bytes.Repeat([]byte{1}, limit+1)},
	}
	raw, err = big.MarshalBinaryWithLimit(0)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := UnmarshalFrameWithLimit(raw, limit); !errors.Is(err, ErrTooLarge) {
		t.Fatalf("outer cap: got %v", err)
	}
}

func TestRejectReservedAddNotification(t *testing.T) {
	f := &Frame{
		TCPCommand: CmdAMSCommand,
		Target:     sampleTarget(),
		Source:     sampleSource(),
		Payload: &AddDeviceNotificationRequest{
			IndexGroup: 1, Length: 4, Reserved: 1,
		},
	}
	if _, err := f.MarshalBinary(); !errors.Is(err, ErrReserved) {
		t.Fatalf("marshal reserved: got %v", err)
	}

	good := &Frame{
		TCPCommand: CmdAMSCommand,
		Target:     sampleTarget(),
		Source:     sampleSource(),
		Payload: &AddDeviceNotificationRequest{
			IndexGroup: 1, Length: 4,
		},
	}
	wire, merr := good.MarshalBinary()
	if merr != nil {
		t.Fatal(merr)
	}
	// Reserved is the seventh (final) 4-byte field of the 28-byte body.
	bodyStart := adsBodyOffset
	le.PutUint32(wire[bodyStart+24:], 1)
	if _, derr := UnmarshalFrame(wire); !errors.Is(derr, ErrReserved) {
		t.Fatalf("decode reserved: got %v", derr)
	}
}

func TestNoPanicOnGarbage(t *testing.T) {
	inputs := [][]byte{
		nil,
		{},
		{0, 0, 0, 0, 4, 0, 0, 0, 0, 0},
		{0, 0, 0, 0, 4, 0, 0xFF, 0xFF, 0xFF, 0xFF},
		bytes.Repeat([]byte{0xFF}, 64),
		bytes.Repeat([]byte{0x00}, minFrameLen),
	}
	for i, in := range inputs {
		func() {
			defer func() {
				if r := recover(); r != nil {
					t.Fatalf("case %d panicked: %v", i, r)
				}
			}()
			_, _ = UnmarshalFrame(in)
		}()
	}
}

func TestMalformedNotifications(t *testing.T) {
	good := &Frame{
		TCPCommand: CmdAMSCommand,
		Target:     sampleTarget(),
		Source:     sampleSource(),
		Payload: &DeviceNotificationRequest{Samples: []NotificationSample{
			{Handle: 1, Data: []byte{9}},
		}},
	}
	raw, err := good.MarshalBinary()
	if err != nil {
		t.Fatal(err)
	}

	// Corrupt the per-sample size to claim far more bytes than available.
	bogus := append([]byte(nil), raw...)
	bodyStart := adsBodyOffset
	// body: totalLen(4) stamps(4) timestamp(4) nSamples(4) handle(4) size(4)
	le.PutUint32(bogus[bodyStart+20:], 1<<24)
	if _, err := UnmarshalFrame(bogus); !errors.Is(err, ErrTruncated) &&
		!errors.Is(err, ErrTooLarge) {
		t.Fatalf("bogus sample size: got %v", err)
	}

	// Zero stamps.
	bogus = append([]byte(nil), raw...)
	le.PutUint32(bogus[bodyStart+4:], 0)
	if _, err := UnmarshalFrame(bogus); err == nil {
		t.Fatal("zero-stamp notification accepted")
	}

	// Total length inconsistent with body.
	bogus = append([]byte(nil), raw...)
	le.PutUint32(bogus[bodyStart:], le.Uint32(bogus[bodyStart:])+4)
	if _, err := UnmarshalFrame(bogus); !errors.Is(err, ErrLengthMismatch) {
		t.Fatalf("notification total mismatch: got %v", err)
	}

	// Encoding an empty notification must fail.
	empty := &Frame{
		TCPCommand: CmdAMSCommand,
		Target:     sampleTarget(),
		Source:     sampleSource(),
		Payload:    &DeviceNotificationRequest{},
	}
	if _, err := empty.MarshalBinary(); err == nil {
		t.Fatal("empty notification encoded")
	}
}
