package cyphal

import "testing"

func FuzzReassemblerNoPanic(f *testing.F) {
	e, _ := NewEncoder(8)
	seed, _ := e.Encode(0x123, 7, []byte("0123456789abcdef"))
	for _, frame := range seed {
		f.Add(frame.CANID, frame.Data)
	}
	f.Add(uint32(0), []byte{})
	f.Add(MaxCANID+1, []byte{0xC0})

	r, err := New(Options{MaxPayload: 256, MaxTransfers: 8, MaxFrameData: 64})
	if err != nil {
		f.Fatal(err)
	}
	f.Fuzz(func(t *testing.T, id uint32, data []byte) {
		_, _ = r.Push(Frame{CANID: id, Data: data})
		_ = r.PushFunc(Frame{CANID: id, Data: data}, func(Transfer) error { return nil })
	})
}

func FuzzStreamDecoderNoPanic(f *testing.F) {
	e, _ := NewEncoder(8)
	frames, _ := e.Encode(0x123, 7, []byte("0123456789abcdef"))
	for _, frame := range frames {
		wire, _ := AppendFrame(nil, frame)
		f.Add(wire)
	}
	f.Add([]byte{})
	f.Add([]byte{0xFF, 0xFF, 0xFF, 0x1F, 0})

	d, err := NewStreamDecoder()
	if err != nil {
		f.Fatal(err)
	}
	f.Fuzz(func(t *testing.T, data []byte) {
		_, _ = d.Feed(data)
		_ = d.Finish()
		d.Reset()
		_, _, _ = ReadFrame(data)
		_, _ = ReadFrames(data)
	})
}
