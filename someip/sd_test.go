package someip

import (
	"bytes"
	"encoding/binary"
	"testing"
)

// buildSD builds an SD payload containing entries referencing options and
// wraps it in a valid SOME/IP message.
func buildSD(t *testing.T, entries []Entry, options []Option) *Message {
	t.Helper()
	sd := &SDMessage{Flags: SDFlagReboot, Entries: entries, Options: options}
	msg := sd.Message()
	data, err := msg.MarshalBinary()
	if err != nil {
		t.Fatal(err)
	}
	var parsed Message
	if err := parsed.UnmarshalBinary(data); err != nil {
		t.Fatal(err)
	}
	return &parsed
}

func sampleEntries() []Entry {
	return []Entry{
		{
			Type: EntryOfferService, Index1: 0, NumOptions1: 1,
			ServiceID: 0x1111, InstanceID: 0x2222, MajorVersion: 3,
			TTL: 5, MinorID: 7,
		},
		{
			Type: EntrySubscribeEventgroup, Index2: 0, NumOptions2: 1,
			ServiceID: 0x3333, InstanceID: 0x4444, MajorVersion: 1,
			TTL: 9, MinorID: 0x00000001,
		},
	}
}

func sampleOptions() []Option {
	body := make([]byte, 9)
	body[0], body[1], body[2], body[3] = 192, 168, 0, 1
	body[5] = L4UDP
	binary.BigEndian.PutUint16(body[6:8], 30490)
	return []Option{{Type: OptionIPv4Endpoint, Length: 9, Body: body}}
}

func TestSDRoundTrip(t *testing.T) {
	msg := buildSD(t, sampleEntries(), sampleOptions())
	sd, err := ParseSD(msg)
	if err != nil {
		t.Fatalf("parse: %v", err)
	}
	if !sd.Reboot() || sd.Unicast() {
		t.Fatalf("flags = 0x%02x", sd.Flags)
	}
	if len(sd.Entries) != 2 || len(sd.Options) != 1 {
		t.Fatalf("counts entries=%d options=%d", len(sd.Entries), len(sd.Options))
	}
	e := sd.Entries[0]
	if e.ServiceID != 0x1111 || e.InstanceID != 0x2222 || e.MajorVersion != 3 ||
		e.TTL != 5 || e.MinorID != 7 || e.Index1 != 0 || e.NumOptions1 != 1 {
		t.Fatalf("entry mismatch: %+v", e)
	}
	ep, err := sd.Options[0].Endpoint()
	if err != nil {
		t.Fatal(err)
	}
	if ep.IP.String() != "192.168.0.1" || ep.Protocol != L4UDP || ep.Port != 30490 {
		t.Fatalf("endpoint mismatch: %+v", ep)
	}

	rebuilt := (&SDMessage{Flags: sd.Flags, Entries: sd.Entries, Options: sd.Options}).Message()
	data1, _ := msg.MarshalBinary()
	data2, _ := rebuilt.MarshalBinary()
	if !bytes.Equal(data1, data2) {
		t.Fatal("re-encoded SD payload differs")
	}
}

func TestSDStreamingEquivalence(t *testing.T) {
	msg := buildSD(t, sampleEntries(), sampleOptions())
	frame, _ := msg.MarshalBinary()

	var reference SDMessage
	ref, err := ParseSD(msg)
	if err != nil {
		t.Fatal(err)
	}
	reference = *ref

	for chunk := 1; chunk <= len(frame); chunk++ {
		d := NewDecoder(0)
		var got *Message
		for off := 0; off < len(frame); off += chunk {
			end := off + chunk
			if end > len(frame) {
				end = len(frame)
			}
			d.Write(frame[off:end])
			m, err := d.Next()
			if err != nil {
				t.Fatalf("chunk=%d: %v", chunk, err)
			}
			if m != nil {
				got = m
			}
		}
		if got == nil {
			t.Fatalf("chunk=%d: no message", chunk)
		}
		sd, err := ParseSD(got)
		if err != nil {
			t.Fatalf("chunk=%d parse: %v", chunk, err)
		}
		if len(sd.Entries) != len(reference.Entries) ||
			len(sd.Options) != len(reference.Options) {
			t.Fatalf("chunk=%d counts differ", chunk)
		}
	}
}

func TestSDStrictValidation(t *testing.T) {
	msg := buildSD(t, sampleEntries(), sampleOptions())
	good, _ := msg.MarshalBinary()

	// Offset of the SD payload inside the SOME/IP frame.
	sdOff := HeaderSize

	t.Run("not sd", func(t *testing.T) {
		other := &Message{ProtocolVersion: ProtocolVersion, MessageType: MsgTypeRequest,
			Payload: good[HeaderSize:]}
		if _, err := ParseSD(other); err != ErrNotSD {
			t.Fatalf("got %v", err)
		}
	})

	t.Run("short payload", func(t *testing.T) {
		var m Message
		if err := m.UnmarshalBinary(good); err != nil {
			t.Fatal(err)
		}
		m.Payload = m.Payload[:5]
		if _, err := ParseSD(&m); err != ErrSDHeader {
			t.Fatalf("got %v", err)
		}
	})

	t.Run("reserved flags", func(t *testing.T) {
		bad := clone(good)
		bad[sdOff] = 0x01
		expectSDError(t, bad, ErrSDFlags)
	})

	t.Run("entries length overruns", func(t *testing.T) {
		bad := clone(good)
		binary.BigEndian.PutUint32(bad[sdOff+4:], 0xFFFF_FFFF)
		expectSDError(t, bad, ErrSDLength)
	})

	t.Run("options length overruns", func(t *testing.T) {
		bad := clone(good)
		binary.BigEndian.PutUint32(bad[sdOff+8:], 0xFFFF_FFFF)
		expectSDError(t, bad, ErrSDLength)
	})

	t.Run("entries not aligned", func(t *testing.T) {
		bad := clone(good)
		binary.BigEndian.PutUint32(bad[sdOff+4:], 4)
		expectSDError(t, bad, ErrSDLength)
	})

	t.Run("trailing bytes", func(t *testing.T) {
		bad := clone(good)
		// Shrink both length fields so one byte remains unaccounted for.
		el := binary.BigEndian.Uint32(bad[sdOff+4:])
		binary.BigEndian.PutUint32(bad[sdOff+4:], el-16)
		expectSDError(t, bad, ErrSDLength)
	})

	t.Run("bad entry type", func(t *testing.T) {
		bad := clone(good)
		bad[sdOff+sdHeaderSize] = 0x55
		expectSDError(t, bad, ErrEntryType)
	})

	t.Run("option index out of bounds", func(t *testing.T) {
		bad := clone(good)
		// Entry 0 first option run: index 1 with one option, only 0 exists.
		bad[sdOff+sdHeaderSize+1] = 1
		expectSDError(t, bad, ErrOptionRun)
	})

	t.Run("option count overruns end", func(t *testing.T) {
		bad := clone(good)
		bad[sdOff+sdHeaderSize+2] = 2
		expectSDError(t, bad, ErrOptionRun)
	})

	t.Run("index nonzero on empty run", func(t *testing.T) {
		entries := sampleEntries()
		entries[0].NumOptions1 = 0
		entries[0].Index1 = 3
		msg := buildSD(t, entries, nil)
		frame, _ := msg.MarshalBinary()
		expectSDError(t, frame, ErrOptionRun)
	})

	t.Run("option length overruns array", func(t *testing.T) {
		bad := clone(good)
		optionsOff := sdOff + sdHeaderSize + 16*len(sampleEntries())
		binary.BigEndian.PutUint16(bad[optionsOff+2:], 200)
		expectSDError(t, bad, ErrOptionLength)
	})

	t.Run("option length zero", func(t *testing.T) {
		bad := clone(good)
		optionsOff := sdOff + sdHeaderSize + 16*len(sampleEntries())
		binary.BigEndian.PutUint16(bad[optionsOff+2:], 0)
		expectSDError(t, bad, ErrOptionLength)
	})

	t.Run("truncated option header", func(t *testing.T) {
		bad := clone(good)
		optionsLenOff := sdOff + 8
		binary.BigEndian.PutUint32(bad[optionsLenOff:], 3)
		expectSDError(t, bad, ErrSDLength)
	})
}

func TestSDOverflowNoPanic(t *testing.T) {
	// Craft entries/options lengths whose sum overflows 32 bits but must be
	// rejected rather than slicing out of bounds.
	msg := buildSD(t, sampleEntries(), sampleOptions())
	frame, _ := msg.MarshalBinary()
	binary.BigEndian.PutUint32(frame[HeaderSize+4:], 0xFFFFFFF0)
	binary.BigEndian.PutUint32(frame[HeaderSize+8:], 0x40)
	expectSDError(t, frame, ErrSDLength)
}

func FuzzParseSD(f *testing.F) {
	f.Add([]byte{})
	f.Fuzz(func(t *testing.T, payload []byte) {
		m := &Message{
			ServiceID: SDServiceID, MethodID: SDMethodID,
			ProtocolVersion: ProtocolVersion, MessageType: MsgTypeNotification,
			Payload: payload,
		}
		_, _ = ParseSD(m) // must never panic
	})
}

func clone(b []byte) []byte { return append([]byte(nil), b...) }

func expectSDError(t *testing.T, frame []byte, want error) {
	t.Helper()
	var m Message
	if err := m.UnmarshalBinary(frame); err != nil {
		t.Fatalf("outer parse: %v", err)
	}
	if _, err := ParseSD(&m); err != want {
		t.Fatalf("got %v, want %v", err, want)
	}
}
