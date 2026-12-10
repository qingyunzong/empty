package ads

import (
	"bytes"
	"errors"
	"reflect"
	"testing"
)

func sampleTarget() Addr {
	return Addr{NetID: MustParseNetID("192.168.0.20.1.1"), Port: 851}
}

func sampleSource() Addr {
	return Addr{NetID: MustParseNetID("10.0.0.5.1.1"), Port: 32905}
}

func allPayloads() []Payload {
	return []Payload{
		&ReadDeviceInfoRequest{},
		&ReadDeviceInfoResponse{MajorVersion: 3, MinorVersion: 1, VersionBuild: 4024, DeviceName: "Plc30"},
		&ReadRequest{IndexGroup: 0xF020, IndexOffset: 0x1234, Length: 128},
		&ReadResponse{Result: 0, Data: bytes.Repeat([]byte{0xAB}, 128)},
		&ReadResponse{Result: 7, Data: nil},
		&WriteRequest{IndexGroup: 0xF020, IndexOffset: 4, Data: []byte{1, 2, 3, 4, 5}},
		&WriteResponse{Result: 0},
		&ReadStateRequest{},
		&ReadStateResponse{ADSState: 5, DeviceState: 0},
		&WriteControlRequest{ADSState: 6, DeviceState: 1, Data: []byte{9, 9}},
		&WriteControlResponse{Result: 0},
		&AddDeviceNotificationRequest{
			IndexGroup:       0x4020,
			IndexOffset:      100,
			Length:           16,
			TransmissionMode: 3,
			MaxDelay:         10,
			CycleTime:        100,
		},
		&AddDeviceNotificationResponse{Result: 0, Handle: 0xDEADBEEF},
		&DeleteDeviceNotificationRequest{Handle: 42},
		&DeleteDeviceNotificationResponse{Result: 0},
		&DeviceNotificationRequest{Samples: []NotificationSample{
			{Handle: 1, Data: []byte{0x01}},
			{Handle: 2, Data: []byte{0x02, 0x03}},
			{Handle: 3, Data: nil},
		}},
		&DeviceNotificationResponse{},
		&ReadWriteRequest{IndexGroup: 0xF020, IndexOffset: 8, ReadLength: 64, Data: []byte("hello")},
		&ReadWriteResponse{Result: 0, Data: []byte("world!")},
	}
}

func TestRoundTripAllCommands(t *testing.T) {
	target, source := sampleTarget(), sampleSource()
	for i, p := range allPayloads() {
		f := &Frame{
			TCPCommand: CmdAMSCommand,
			Target:     target,
			Source:     source,
			InvokeID:   uint32(1000 + i),
			Payload:    p,
		}
		raw, err := f.MarshalBinary()
		if err != nil {
			t.Fatalf("case %d (%T): marshal: %v", i, p, err)
		}
		got, err := UnmarshalFrame(raw)
		if err != nil {
			t.Fatalf("case %d (%T): unmarshal: %v", i, p, err)
		}
		if got.TCPCommand != CmdAMSCommand ||
			got.Flags != FlagADS ||
			!reflect.DeepEqual(got.Target, target) ||
			!reflect.DeepEqual(got.Source, source) ||
			got.Command != p.ADSCommand() ||
			got.InvokeID != f.InvokeID {
			t.Fatalf("case %d (%T): header mismatch: %+v", i, p, got)
		}
		wantFlags := uint16(0)
		if _, ok := p.(adSResponse); ok {
			wantFlags = FlagResponse
		}
		if got.StateFlags != wantFlags {
			t.Fatalf("case %d (%T): state flags = %#x, want %#x", i, p, got.StateFlags, wantFlags)
		}
		if !reflect.DeepEqual(got.Payload, p) {
			t.Fatalf("case %d (%T): payload mismatch\n got  %#v\n want %#v", i, p, got.Payload, p)
		}

		raw2, err := got.MarshalBinary()
		if err != nil {
			t.Fatalf("case %d: remarshal: %v", i, err)
		}
		if !bytes.Equal(raw, raw2) {
			t.Fatalf("case %d: wire bytes differ on re-marshal", i)
		}
	}
}

func TestKeepAliveFrame(t *testing.T) {
	f := &Frame{
		TCPCommand: CmdAMSNoData,
		Flags:      FlagNoADS,
		Target:     sampleTarget(),
		Source:     sampleSource(),
		Data:       []byte{0xAA, 0xBB},
	}
	raw, err := f.MarshalBinary()
	if err != nil {
		t.Fatal(err)
	}
	got, err := UnmarshalFrame(raw)
	if err != nil {
		t.Fatal(err)
	}
	if got.TCPCommand != CmdAMSNoData || !bytes.Equal(got.Data, f.Data) {
		t.Fatalf("keep-alive mismatch: %+v", got)
	}
}

func TestNetID(t *testing.T) {
	id, err := ParseNetID("1.2.3.4.5.6")
	if err != nil {
		t.Fatal(err)
	}
	if id.String() != "1.2.3.4.5.6" {
		t.Fatalf("String() = %q", id.String())
	}
	for _, bad := range []string{"1.2.3.4.5", "1.2.3.4.5.256", "a.b.c.d.e.f", "1.2.3.4.5.6.7"} {
		if _, err := ParseNetID(bad); err == nil {
			t.Fatalf("ParseNetID(%q) succeeded", bad)
		}
	}
}

func validFrameBytes(t *testing.T) []byte {
	t.Helper()
	f := &Frame{
		TCPCommand: CmdAMSCommand,
		Target:     sampleTarget(),
		Source:     sampleSource(),
		InvokeID:   1,
		Payload:    &ReadRequest{IndexGroup: 1, IndexOffset: 2, Length: 4},
	}
	raw, err := f.MarshalBinary()
	if err != nil {
		t.Fatal(err)
	}
	return raw
}

func TestRejectReservedHeader(t *testing.T) {
	raw := validFrameBytes(t)
	raw[0] = 0x01
	if _, err := UnmarshalFrame(raw); !errors.Is(err, ErrReserved) {
		t.Fatalf("got %v, want ErrReserved", err)
	}
	raw = validFrameBytes(t)
	raw[1] = 0x10
	if _, err := UnmarshalFrame(raw); !errors.Is(err, ErrReserved) {
		t.Fatalf("got %v, want ErrReserved", err)
	}
}

func TestRejectIllegalFlags(t *testing.T) {
	raw := validFrameBytes(t)
	raw[4] = 0x14
	if _, err := UnmarshalFrame(raw); !errors.Is(err, ErrFlags) {
		t.Fatalf("unknown flag bit: got %v", err)
	}
	raw = validFrameBytes(t)
	raw[4], raw[5] = 0x00, 0x00
	if _, err := UnmarshalFrame(raw); !errors.Is(err, ErrFlags) {
		t.Fatalf("missing ADS flag: got %v", err)
	}
	raw = validFrameBytes(t)
	raw[4] = 0x0C
	if _, err := UnmarshalFrame(raw); !errors.Is(err, ErrFlags) {
		t.Fatalf("conflicting ADS/NoADS: got %v", err)
	}
}

func TestRejectOuterInnerLengthMismatch(t *testing.T) {
	raw := validFrameBytes(t)
	withTrailer := append(append([]byte(nil), raw...), 0xFF)
	if _, err := UnmarshalFrame(withTrailer); !errors.Is(err, ErrLengthMismatch) {
		t.Fatalf("trailer: got %v", err)
	}

	raw = validFrameBytes(t)
	le.PutUint32(raw[6:], le.Uint32(raw[6:])-1)
	if _, err := UnmarshalFrame(raw); !errors.Is(err, ErrLengthMismatch) {
		t.Fatalf("shrunken outer: got %v", err)
	}

	raw = validFrameBytes(t)
	innerPos := adsHeaderOffset + 4
	le.PutUint32(raw[innerPos:], le.Uint32(raw[innerPos:])+1)
	if _, err := UnmarshalFrame(raw); !errors.Is(err, ErrLengthMismatch) {
		t.Fatalf("inner mismatch: got %v", err)
	}
}

func TestRejectTruncation(t *testing.T) {
	raw := validFrameBytes(t)
	for cut := 1; cut < len(raw); cut++ {
		_, err := UnmarshalFrame(raw[:cut])
		if err == nil {
			t.Fatalf("truncated frame of %d/%d bytes accepted", cut, len(raw))
		}
		if !errors.Is(err, ErrTruncated) && !errors.Is(err, ErrLengthMismatch) {
			t.Fatalf("cut %d: unexpected error %v", cut, err)
		}
	}
}

func TestRejectUnknownCommand(t *testing.T) {
	raw := validFrameBytes(t)
	le.PutUint16(raw[adsHeaderOffset:], 999)
	if _, err := UnmarshalFrame(raw); !errors.Is(err, ErrUnknownCommand) {
		t.Fatalf("got %v, want ErrUnknownCommand", err)
	}
}

func TestRejectBadDeviceName(t *testing.T) {
	f := &Frame{
		TCPCommand: CmdAMSCommand,
		Target:     sampleTarget(),
		Source:     sampleSource(),
		Payload:    &ReadDeviceInfoResponse{DeviceName: string(make([]byte, 17))},
	}
	if _, err := f.MarshalBinary(); !errors.Is(err, ErrInvalid) {
		t.Fatalf("got %v, want ErrInvalid", err)
	}
}

func TestCommandIDMismatch(t *testing.T) {
	f := &Frame{
		TCPCommand: CmdAMSCommand,
		Command:    CmdWrite,
		Target:     sampleTarget(),
		Source:     sampleSource(),
		Payload:    &ReadRequest{Length: 1},
	}
	if _, err := f.MarshalBinary(); err == nil {
		t.Fatal("expected command/payload mismatch error")
	}
}
