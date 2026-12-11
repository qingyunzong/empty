package cyphal

import (
	"bytes"
	"errors"
	"fmt"
	"sync"
	"testing"
)

func mustEncoder(t *testing.T, maxFrameData int, layout CRCLayout) *Encoder {
	t.Helper()
	e, err := NewEncoder(maxFrameData)
	if err != nil {
		t.Fatal(err)
	}
	e.Layout = layout
	return e
}

func mustEncode(t *testing.T, e *Encoder, canID uint32, tid uint8, payload []byte) []Frame {
	t.Helper()
	frames, err := e.Encode(canID, tid, payload)
	if err != nil {
		t.Fatal(err)
	}
	return frames
}

func feedAll(t *testing.T, r *Reassembler, frames []Frame) []*Transfer {
	t.Helper()
	var transfers []*Transfer
	for i, f := range frames {
		tr, err := r.Push(f)
		if err != nil {
			t.Fatalf("frame %d: %v", i, err)
		}
		if tr != nil {
			transfers = append(transfers, tr)
		}
	}
	return transfers
}

func TestTailByte(t *testing.T) {
	tests := []struct {
		start, end, toggle bool
		tid                uint8
		want               TailByte
	}{
		{true, true, false, 0, 0xC0},
		{true, true, false, 31, 0xDF},
		{true, false, false, 7, 0x87},
		{false, false, true, 9, 0x29},
		{false, true, true, 31, 0x7F},
	}
	for _, tc := range tests {
		got, err := MakeTailByte(tc.start, tc.end, tc.toggle, tc.tid)
		if err != nil {
			t.Fatal(err)
		}
		if got != tc.want {
			t.Fatalf("MakeTailByte = %#02x, want %#02x", got, tc.want)
		}
		if got.StartOfTransfer() != tc.start ||
			got.EndOfTransfer() != tc.end ||
			got.ToggleBit() != tc.toggle ||
			got.TransferID() != tc.tid {
			t.Fatalf("round trip mismatch for %#02x", got)
		}
	}
	if _, err := MakeTailByte(true, false, true, 1); !errors.Is(err, ErrInvalidTailByte) {
		t.Fatalf("start+toggle error = %v", err)
	}
	if _, err := MakeTailByte(true, true, false, 32); !errors.Is(err, ErrInvalidTailByte) {
		t.Fatalf("TID 32 error = %v", err)
	}
}

func TestRoundTripPayloads(t *testing.T) {
	lengths := []int{0, 1, 2, 6, 7, 8, 9, 13, 14, 15, 20, 63, 64, 65, 127, 1024, 4096}
	for _, maxFrameData := range []int{8, 12, 64} {
		for _, layout := range []CRCLayout{CRCTrailer, CRCPrefix} {
			for _, n := range lengths {
				name := fmt.Sprintf("mtu%d/layout%d/len%d", maxFrameData, layout, n)
				t.Run(name, func(t *testing.T) {
					payload := make([]byte, n)
					for i := range payload {
						payload[i] = byte(i*37 + 11)
					}
					e := mustEncoder(t, maxFrameData, layout)
					frames := mustEncode(t, e, 0x12345, 17, payload)

					r, err := New(Options{
						MaxPayload:   4096,
						MaxTransfers: 8,
						MaxFrameData: maxFrameData,
					})
					if err != nil {
						t.Fatal(err)
					}
					transfers := feedAll(t, r, frames)
					if len(transfers) != 1 {
						t.Fatalf("got %d transfers, want 1", len(transfers))
					}
					got := transfers[0]
					if !bytes.Equal(got.Payload, payload) {
						t.Fatalf("payload mismatch: got %d bytes, want %d", len(got.Payload), len(payload))
					}
					if got.TransferID != 17 || got.CANID != 0x12345 {
						t.Fatalf("metadata = %#v", got)
					}
					if got.SingleFrame != (len(payload) <= maxFrameData-1) {
						t.Fatalf("SingleFrame = %t", got.SingleFrame)
					}
					if got.Frames != len(frames) {
						t.Fatalf("Frames = %d, want %d", got.Frames, len(frames))
					}
					if !got.SingleFrame && got.CRC != CRC16CCITTFalse(payload) {
						t.Fatalf("CRC = %#04x", got.CRC)
					}
				})
			}
		}
	}
}

func TestTransferIDIsolation(t *testing.T) {
	e := mustEncoder(t, 8, CRCTrailer)
	payloadA := []byte("transfer-A-0123456789")
	payloadB := []byte("transfer-B-9876543210")
	framesA := mustEncode(t, e, 0x123, 1, payloadA)
	framesB := mustEncode(t, e, 0x123, 2, payloadB)
	if len(framesA) != len(framesB) {
		t.Fatal("test payloads produced different frame counts")
	}

	r, err := New(Options{MaxPayload: 4096, MaxTransfers: 8, MaxFrameData: 8})
	if err != nil {
		t.Fatal(err)
	}
	var got []*Transfer
	for i := range framesA {
		for _, f := range []Frame{framesA[i], framesB[i]} {
			tr, err := r.Push(f)
			if err != nil {
				t.Fatal(err)
			}
			if tr != nil {
				got = append(got, tr)
			}
		}
	}
	if len(got) != 2 {
		t.Fatalf("got %d transfers", len(got))
	}
	if got[0].TransferID != 1 || !bytes.Equal(got[0].Payload, payloadA) {
		t.Fatalf("first transfer = %#v", got[0])
	}
	if got[1].TransferID != 2 || !bytes.Equal(got[1].Payload, payloadB) {
		t.Fatalf("second transfer = %#v", got[1])
	}
}

func TestSameTIDDifferentSessionsInterleave(t *testing.T) {
	e := mustEncoder(t, 8, CRCTrailer)
	payloadA := []byte("session-A-0123456789")
	payloadB := []byte("session-B-9876543210")
	framesA := mustEncode(t, e, 0x100, 5, payloadA)
	framesB := mustEncode(t, e, 0x101, 5, payloadB)

	r, err := New(Options{MaxPayload: 4096, MaxTransfers: 8, MaxFrameData: 8})
	if err != nil {
		t.Fatal(err)
	}
	var got []*Transfer
	for i := range framesA {
		for _, f := range []Frame{framesA[i], framesB[i]} {
			tr, err := r.Push(f)
			if err != nil {
				t.Fatal(err)
			}
			if tr != nil {
				got = append(got, tr)
			}
		}
	}
	if len(got) != 2 || !bytes.Equal(got[0].Payload, payloadA) || !bytes.Equal(got[1].Payload, payloadB) {
		t.Fatalf("transfers = %#v", got)
	}
}

func TestPriorityChangesDoNotSplitSession(t *testing.T) {
	e := mustEncoder(t, 8, CRCTrailer)
	payload := []byte("priority-independent-session")
	frames := mustEncode(t, e, 0x0012345, 9, payload)
	for i := range frames {
		frames[i].CANID |= uint32(i&7) << 26
	}

	r, _ := New(Options{MaxPayload: 4096, MaxTransfers: 4, MaxFrameData: 8})
	transfers := feedAll(t, r, frames)
	if len(transfers) != 1 || !bytes.Equal(transfers[0].Payload, payload) {
		t.Fatalf("transfers = %#v", transfers)
	}
}

func TestMalformedFramesAreRejected(t *testing.T) {
	e := mustEncoder(t, 8, CRCTrailer)
	payload := []byte("0123456789abcdefghij")
	frames := mustEncode(t, e, 0x222, 3, payload)
	if len(frames) < 4 {
		t.Fatal("test requires at least four frames")
	}

	tests := []struct {
		name string
		run  func(*Reassembler) error
		want error
	}{
		{
			name: "empty frame",
			run: func(r *Reassembler) error {
				_, err := r.Push(Frame{CANID: 1})
				return err
			},
			want: ErrEmptyFrame,
		},
		{
			name: "invalid CAN ID",
			run: func(r *Reassembler) error {
				_, err := r.Push(Frame{CANID: MaxCANID + 1, Data: []byte{0xC0}})
				return err
			},
			want: ErrInvalidCANID,
		},
		{
			name: "oversized frame",
			run: func(r *Reassembler) error {
				_, err := r.Push(Frame{CANID: 1, Data: make([]byte, 9)})
				return err
			},
			want: ErrFrameTooLarge,
		},
		{
			name: "start with toggle",
			run: func(r *Reassembler) error {
				_, err := r.Push(Frame{CANID: 1, Data: []byte{0xAA, byte(TailStartOfTransfer | TailToggle)}})
				return err
			},
			want: ErrInvalidTailByte,
		},
		{
			name: "single with toggle",
			run: func(r *Reassembler) error {
				_, err := r.Push(Frame{CANID: 1, Data: []byte{0xAA, byte(TailStartOfTransfer | TailEndOfTransfer | TailToggle)}})
				return err
			},
			want: ErrInvalidTailByte,
		},
		{
			name: "continuation without start",
			run: func(r *Reassembler) error {
				_, err := r.Push(Frame{CANID: 1, Data: []byte{0xAA, 0x21}})
				return err
			},
			want: ErrMissingStart,
		},
		{
			name: "wrong toggle",
			run: func(r *Reassembler) error {
				if _, err := r.Push(frames[0]); err != nil {
					return err
				}
				bad := cloneFrame(frames[1])
				bad.Data[len(bad.Data)-1] &^= byte(TailToggle)
				_, err := r.Push(bad)
				return err
			},
			want: ErrUnexpectedToggle,
		},
		{
			name: "wrong transfer ID",
			run: func(r *Reassembler) error {
				if _, err := r.Push(frames[0]); err != nil {
					return err
				}
				bad := cloneFrame(frames[1])
				bad.Data[len(bad.Data)-1] = byte(TailToggle | 4)
				_, err := r.Push(bad)
				return err
			},
			want: ErrUnexpectedTransferID,
		},
		{
			name: "missing middle frame toggles",
			run: func(r *Reassembler) error {
				if _, err := r.Push(frames[0]); err != nil {
					return err
				}
				_, err := r.Push(frames[2])
				return err
			},
			want: ErrUnexpectedToggle,
		},
		{
			name: "missing two middle frames CRC",
			run: func(r *Reassembler) error {
				if _, err := r.Push(frames[0]); err != nil {
					return err
				}
				_, err := r.Push(frames[3])
				return err
			},
			want: ErrTransferCRC,
		},
		{
			name: "corrupt payload CRC",
			run: func(r *Reassembler) error {
				if _, err := r.Push(frames[0]); err != nil {
					return err
				}
				bad := cloneFrame(frames[1])
				bad.Data[0] ^= 0x80
				_, err := r.Push(bad)
				if err != nil {
					return err
				}
				for _, f := range frames[2:] {
					if _, err = r.Push(f); err != nil {
						return err
					}
				}
				return nil
			},
			want: ErrTransferCRC,
		},
		{
			name: "short non-final frame",
			run: func(r *Reassembler) error {
				if _, err := r.Push(frames[0]); err != nil {
					return err
				}
				bad := cloneFrame(frames[1])
				bad.Data = append(bad.Data[:len(bad.Data)-2], bad.Data[len(bad.Data)-1])
				_, err := r.Push(bad)
				return err
			},
			want: ErrInvalidFrameLength,
		},
		{
			name: "tail-only first multi frame",
			run: func(r *Reassembler) error {
				_, err := r.Push(Frame{CANID: 1, Data: []byte{byte(TailStartOfTransfer)}})
				return err
			},
			want: ErrInvalidFrameLength,
		},
		{
			name: "payload beyond configured limit",
			run: func(r *Reassembler) error {
				_, err := r.Push(Frame{CANID: 1, Data: append(make([]byte, 7), byte(TailStartOfTransfer))})
				return err
			},
			want: ErrPayloadTooLarge,
		},
	}

	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			opts := Options{MaxPayload: 4096, MaxTransfers: 4, MaxFrameData: 8}
			if tc.name == "payload beyond configured limit" {
				opts.MaxPayload = 1
			}
			r, err := New(opts)
			if err != nil {
				t.Fatal(err)
			}
			err = tc.run(r)
			if !errors.Is(err, tc.want) {
				t.Fatalf("error = %v, want %v", err, tc.want)
			}
		})
	}
}

func TestTruncatedAndRestartedTransfers(t *testing.T) {
	e := mustEncoder(t, 8, CRCTrailer)
	payload := []byte("0123456789abcdefghij")
	frames := mustEncode(t, e, 0x55, 11, payload)

	r, _ := New(Options{MaxPayload: 4096, MaxTransfers: 4, MaxFrameData: 8})
	tr, err := r.Push(frames[0])
	if err != nil || tr != nil {
		t.Fatalf("first frame: transfer=%v err=%v", tr, err)
	}
	if r.ActiveTransfers() != 1 {
		t.Fatalf("active transfers = %d", r.ActiveTransfers())
	}
	if dropped := r.DropIncomplete(); dropped != 1 {
		t.Fatalf("dropped transfers = %d", dropped)
	}
	// A new SOT for the same session and TID abandons the truncated transfer.
	if _, err = r.Push(frames[0]); err != nil {
		t.Fatal(err)
	}
	transfers := feedAll(t, r, frames[1:])
	if len(transfers) != 1 || !bytes.Equal(transfers[0].Payload, payload) {
		t.Fatalf("transfers = %#v", transfers)
	}
}

func TestSessionTableEvictionIsBounded(t *testing.T) {
	r, err := New(Options{MaxPayload: 256, MaxTransfers: 2, MaxFrameData: 8})
	if err != nil {
		t.Fatal(err)
	}
	start := func(tid uint8, id uint32) Frame {
		return Frame{CANID: id, Data: []byte{0x11, 0x22, byte(TailStartOfTransfer | TailByte(tid))}}
	}
	if _, err := r.Push(start(1, 0x100)); err != nil {
		t.Fatal(err)
	}
	if _, err := r.Push(start(2, 0x101)); err != nil {
		t.Fatal(err)
	}
	if _, err := r.Push(start(3, 0x102)); err != nil {
		t.Fatal(err)
	}
	if got := r.ActiveTransfers(); got != 2 {
		t.Fatalf("active transfers = %d, want 2", got)
	}
	if got := r.Stats().Evictions; got != 1 {
		t.Fatalf("evictions = %d, want 1", got)
	}
}

func TestWorkingMemoryLimit(t *testing.T) {
	r, err := New()
	if err != nil {
		t.Fatal(err)
	}
	if got := r.WorkingMemoryBytes(); got > WorkingMemoryLimit {
		t.Fatalf("working memory = %d > %d", got, WorkingMemoryLimit)
	}

	r, err = New(Options{MaxPayload: 8192, MaxTransfers: 8, MaxFrameData: 64})
	if err != nil {
		t.Fatal(err)
	}
	if got := r.WorkingMemoryBytes(); got > WorkingMemoryLimit {
		t.Fatalf("working memory = %d > %d", got, WorkingMemoryLimit)
	}
	if _, err = New(Options{MaxPayload: 4096, MaxTransfers: 32, MaxFrameData: 8}); !errors.Is(err, ErrInvalidOptions) {
		t.Fatalf("over-limit options error = %v", err)
	}
}

func TestConcurrentPush(t *testing.T) {
	const workers = 8
	r, err := New(Options{MaxPayload: 4096, MaxTransfers: workers, MaxFrameData: 8})
	if err != nil {
		t.Fatal(err)
	}
	e := mustEncoder(t, 8, CRCTrailer)

	var wg sync.WaitGroup
	errs := make(chan error, workers)
	allFrames := make([][]Frame, workers)
	payloads := make([][]byte, workers)
	for w := 0; w < workers; w++ {
		payloads[w] = bytes.Repeat([]byte{byte(w + 1)}, 80+w)
		allFrames[w] = mustEncode(t, e, uint32(0x200+w), uint8(w), payloads[w])
	}
	for w := 0; w < workers; w++ {
		wg.Add(1)
		go func(w int) {
			defer wg.Done()
			payload := payloads[w]
			frames := allFrames[w]
			var completed *Transfer
			for _, f := range frames {
				tr, err := r.Push(f)
				if err != nil {
					errs <- err
					return
				}
				if tr != nil {
					completed = tr
				}
			}
			if completed == nil || !bytes.Equal(completed.Payload, payload) {
				errs <- fmt.Errorf("worker %d got incomplete or corrupt transfer", w)
			}
		}(w)
	}
	wg.Wait()
	close(errs)
	for err := range errs {
		t.Error(err)
	}
	if got := r.ActiveTransfers(); got != 0 {
		t.Fatalf("active transfers = %d", got)
	}
	if got := r.Stats().MultiFrameTransfers; got != workers {
		t.Fatalf("completed transfers = %d, want %d", got, workers)
	}
}

func TestPushFuncZeroCopy(t *testing.T) {
	e := mustEncoder(t, 8, CRCTrailer)
	payload := []byte("callback payload 0123456789")
	frames := mustEncode(t, e, 0x777, 4, payload)
	r, _ := New(Options{MaxPayload: 4096, MaxTransfers: 4, MaxFrameData: 8})

	saw := false
	for _, f := range frames {
		err := r.PushFunc(f, func(tr Transfer) error {
			saw = true
			if !bytes.Equal(tr.Payload, payload) {
				return fmt.Errorf("payload mismatch")
			}
			return nil
		})
		if err != nil {
			t.Fatal(err)
		}
	}
	if !saw {
		t.Fatal("callback not invoked")
	}
}

func cloneFrame(f Frame) Frame {
	return Frame{CANID: f.CANID, Data: append([]byte(nil), f.Data...)}
}
