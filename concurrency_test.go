package framecodec

import (
	"bytes"
	"fmt"
	"sync"
	"testing"
)

func TestConcurrentStatelessDecoders(t *testing.T) {
	frameBytes, err := EncodeFrameRelaySNAP(0x155, [3]byte{0x00, 0x80, 0xC2}, 0x0001, bytes.Repeat([]byte{0xAB}, 96))
	if err != nil {
		t.Fatal(err)
	}
	aal5Bytes, err := EncodeAAL5(bytes.Repeat([]byte{0xCD}, 333))
	if err != nil {
		t.Fatal(err)
	}

	const goroutines = 32
	const iterations = 2000
	start := make(chan struct{})
	errorsCh := make(chan error, goroutines)
	var wg sync.WaitGroup
	wg.Add(goroutines)

	for worker := 0; worker < goroutines; worker++ {
		go func() {
			defer wg.Done()
			<-start
			for i := 0; i < iterations; i++ {
				frame, err := DecodeFrameRelay(frameBytes)
				if err != nil {
					errorsCh <- fmt.Errorf("frame: %w", err)
					return
				}
				if frame.Address.DLCI != 0x155 || !bytes.Equal(frame.Payload, frameBytes[frame.HeaderLength:]) {
					errorsCh <- fmt.Errorf("frame fields changed")
					return
				}
				pdu, err := DecodeAAL5(aal5Bytes)
				if err != nil {
					errorsCh <- fmt.Errorf("AAL5: %w", err)
					return
				}
				if len(pdu.Payload) != 333 || !bytes.Equal(pdu.Payload, aal5Bytes[:333]) {
					errorsCh <- fmt.Errorf("AAL5 payload changed")
					return
				}
			}
		}()
	}

	close(start)
	wg.Wait()
	close(errorsCh)
	for err := range errorsCh {
		t.Error(err)
	}
}

func TestConcurrentStreamDecoderMethods(t *testing.T) {
	stream := NewStreamDecoder()
	const goroutines = 16
	const iterations = 1000
	start := make(chan struct{})
	var wg sync.WaitGroup
	wg.Add(goroutines)

	for worker := 0; worker < goroutines; worker++ {
		go func() {
			defer wg.Done()
			<-start
			for i := 0; i < iterations; i++ {
				_ = stream.Len()
				if i%7 == 0 {
					stream.Reset()
				}
			}
		}()
	}

	close(start)
	wg.Wait()
	if stream.Len() != 0 {
		t.Fatalf("len=%d", stream.Len())
	}
}
