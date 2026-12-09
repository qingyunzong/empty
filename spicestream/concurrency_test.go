package spicestream_test

import (
	"bytes"
	"errors"
	"io"
	"sync"
	"sync/atomic"
	"testing"

	"prescreen.local/ps-cc6a3daa3c/spicestream"
)

func TestConcurrentReadersHaveNoSharedState(t *testing.T) {
	stream := buildMiniStream(2000, 16)
	options := []spicestream.Option{
		spicestream.WithFormat(spicestream.FormatMini),
		spicestream.WithChannel(spicestream.ChannelDisplay, spicestream.DirectionServerToClient),
	}

	var wg sync.WaitGroup
	for goroutine := 0; goroutine < 16; goroutine++ {
		wg.Add(1)
		go func(id int) {
			defer wg.Done()
			reader := spicestream.NewReader(bytes.NewReader(stream), options...)
			for index := 0; index < 2000; index++ {
				frame, err := reader.ReadFrame()
				if err != nil {
					t.Errorf("reader %d frame %d: %v", id, index, err)
					return
				}
				if frame.Type != []uint16{101, 102, 103, 104, 105, 122, 302}[index%7] {
					t.Errorf("reader %d frame %d unexpected type %d", id, index, frame.Type)
					return
				}
				if len(frame.Body) != 16 {
					t.Errorf("reader %d frame %d body length %d", id, index, len(frame.Body))
					return
				}
			}
		}(goroutine)
	}
	wg.Wait()
}

func TestSameReaderConcurrentCallsAreSerialized(t *testing.T) {
	stream := buildMiniStream(5000, 8)
	reader := spicestream.NewMiniReader(bytes.NewReader(stream),
		spicestream.WithChannel(spicestream.ChannelDisplay, spicestream.DirectionServerToClient))

	var received atomic.Int64
	var failures atomic.Int64
	var wg sync.WaitGroup
	for goroutine := 0; goroutine < 8; goroutine++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for {
				frame, err := reader.ReadFrame()
				if errors.Is(err, io.EOF) {
					return
				}
				if err != nil {
					failures.Add(1)
					t.Errorf("concurrent ReadFrame: %v", err)
					return
				}
				if len(frame.Body) != 8 {
					failures.Add(1)
					t.Errorf("unexpected body length %d", len(frame.Body))
				}
				received.Add(1)
			}
		}()
	}
	wg.Wait()
	if failures.Load() != 0 {
		t.Fatalf("concurrent reader failures: %d", failures.Load())
	}
	if received.Load() != 5000 {
		t.Fatalf("received %d frames, want 5000", received.Load())
	}
}

func TestConcurrentWriters(t *testing.T) {
	var buffer bytes.Buffer
	writer := spicestream.NewWriter(&buffer)
	frame := &spicestream.Frame{
		Header: spicestream.Header{
			Format: spicestream.FormatMini,
			Type:   101,
			Size:   4,
		},
		Body: []byte("test"),
	}
	var wg sync.WaitGroup
	for goroutine := 0; goroutine < 16; goroutine++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for i := 0; i < 100; i++ {
				if err := writer.WriteFrame(frame); err != nil {
					t.Errorf("WriteFrame: %v", err)
				}
			}
		}()
	}
	wg.Wait()
	if buffer.Len() != 16*(6+4)*100 {
		t.Fatalf("buffer length = %d", buffer.Len())
	}
}
