package sctp

import (
	"bytes"
	"errors"
	"math/rand"
	"runtime"
	"sync"
	"testing"
)

func framedPackets(t *testing.T) ([][]byte, []byte) {
	t.Helper()
	packets := [][]byte{
		testSCTPPacket(t).Raw(),
	}
	for i := 0; i < 4; i++ {
		packets = append(packets, testSCTPPacket(t).Raw())
	}

	encoder := NewFrameEncoder()
	var stream bytes.Buffer
	for _, packet := range packets {
		if _, err := encoder.Write(&stream, packet); err != nil {
			t.Fatalf("encoder.Write: %v", err)
		}
	}
	return packets, stream.Bytes()
}

func TestStreamFragmentEquivalence(t *testing.T) {
	packets, stream := framedPackets(t)

	splits := [][]int{
		{1},
		{2},
		{3},
		{7},
		{13},
		{64},
		{len(stream)},
	}
	for _, split := range splits {
		decoder := NewFrameDecoder()
		var got [][]byte
		for offset := 0; offset < len(stream); {
			end := offset + split[0]
			if end > len(stream) {
				end = len(stream)
			}
			if _, err := decoder.Write(stream[offset:end]); err != nil {
				t.Fatalf("split %d write: %v", split[0], err)
			}
			for {
				packet, err := decoder.Next()
				if errors.Is(err, ErrNoPacket) {
					break
				}
				if err != nil {
					t.Fatalf("split %d next: %v", split[0], err)
				}
				got = append(got, packet)
			}
			offset = end
		}
		if len(got) != len(packets) {
			t.Fatalf("split %d: got %d packets, want %d", split[0], len(got), len(packets))
		}
		for i := range packets {
			if !bytes.Equal(got[i], packets[i]) {
				t.Fatalf("split %d packet %d differs", split[0], i)
			}
		}
		if decoder.Buffered() != 0 {
			t.Fatalf("split %d left %d buffered bytes", split[0], decoder.Buffered())
		}
	}
}

func TestStreamRandomizedFragments(t *testing.T) {
	packets, stream := framedPackets(t)
	decoder := NewFrameDecoder()
	rng := rand.New(rand.NewSource(1))

	var got [][]byte
	for offset := 0; offset < len(stream); {
		step := 1 + rng.Intn(37)
		end := offset + step
		if end > len(stream) {
			end = len(stream)
		}
		if _, err := decoder.Write(stream[offset:end]); err != nil {
			t.Fatalf("write: %v", err)
		}
		for {
			packet, err := decoder.Next()
			if errors.Is(err, ErrNoPacket) {
				break
			}
			if err != nil {
				t.Fatalf("next: %v", err)
			}
			got = append(got, packet)
		}
		offset = end
	}
	if len(got) != len(packets) {
		t.Fatalf("got %d packets, want %d", len(got), len(packets))
	}
	for i := range packets {
		if !bytes.Equal(got[i], packets[i]) {
			t.Fatalf("randomized packet %d differs", i)
		}
	}
}

func TestStreamDecoderCloseAndErrors(t *testing.T) {
	decoder := NewFrameDecoder()
	if _, err := decoder.Next(); !errors.Is(err, ErrNoPacket) {
		t.Fatalf("empty Next err = %v", err)
	}
	if err := decoder.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}
	if _, err := decoder.Next(); !errors.Is(err, ErrDecoderClosed) {
		t.Fatalf("closed Next err = %v", err)
	}
	if _, err := decoder.Write([]byte{0}); !errors.Is(err, ErrDecoderClosed) {
		t.Fatalf("closed Write err = %v", err)
	}

	badPrefix := make([]byte, 4)
	badPrefix[3] = 4 // frame length 4 < 12-byte common header
	decoder2 := NewFrameDecoder()
	if _, err := decoder2.Write(badPrefix); !errors.Is(err, ErrInvalidFrame) {
		t.Fatalf("invalid frame err = %v", err)
	}
	if _, err := decoder2.Write(badPrefix); !errors.Is(err, ErrInvalidFrame) {
		t.Fatalf("poisoned decoder err = %v", err)
	}

	huge := make([]byte, 4)
	huge[0] = 0x7f
	decoder3 := NewFrameDecoder(WithMaxFrameSize(1024))
	if _, err := decoder3.Write(huge); !errors.Is(err, ErrFrameTooLarge) {
		t.Fatalf("oversized frame err = %v", err)
	}

	encoder := NewFrameEncoder()
	if _, err := encoder.Encode(make([]byte, 11)); !errors.Is(err, ErrShortPacket) {
		t.Fatalf("short encode err = %v", err)
	}
}

func TestStreamConcurrent(t *testing.T) {
	packets, stream := framedPackets(t)

	var wg sync.WaitGroup
	for worker := 0; worker < 4; worker++ {
		wg.Add(1)
		go func(seed int64) {
			defer wg.Done()
			decoder := NewFrameDecoder()
			encoder := NewFrameEncoder()
			rng := rand.New(rand.NewSource(seed))

			var wg2 sync.WaitGroup
			wg2.Add(2)
			var writeErr error
			go func() {
				defer wg2.Done()
				for offset := 0; offset < len(stream); {
					step := 1 + rng.Intn(23)
					end := offset + step
					if end > len(stream) {
						end = len(stream)
					}
					if _, err := decoder.Write(stream[offset:end]); err != nil {
						writeErr = err
						return
					}
					offset = end
				}
			}()

			var got [][]byte
			go func() {
				defer wg2.Done()
				for len(got) < len(packets) {
					packet, err := decoder.Next()
					if errors.Is(err, ErrNoPacket) {
						runtime.Gosched()
						continue
					}
					if err != nil {
						return
					}
					got = append(got, packet)
				}
			}()
			wg2.Wait()

			if writeErr != nil {
				t.Errorf("worker write: %v", writeErr)
				return
			}
			if len(got) != len(packets) {
				t.Errorf("worker got %d packets, want %d", len(got), len(packets))
				return
			}
			for i := range packets {
				if !bytes.Equal(got[i], packets[i]) {
					t.Errorf("worker packet %d differs", i)
					return
				}
			}

			// The encoder must be usable concurrently as well.
			frame, err := encoder.Encode(packets[0])
			if err != nil || len(frame) != 4+len(packets[0]) {
				t.Errorf("worker encode: %v", err)
			}
		}(int64(worker + 100))
	}
	wg.Wait()
}
