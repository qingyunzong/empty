package mpegts

import (
	"fmt"
	"sync"
	"testing"
)

func TestConcurrentProgramStreamsRace(t *testing.T) {
	const workers = 24
	const packetsPerWorker = 256

	streams := make([][]byte, workers)
	for worker := 0; worker < workers; worker++ {
		var stream []byte
		pid := PID(0x0300 + worker)
		for packetIndex := 0; packetIndex < packetsPerWorker; packetIndex++ {
			payload := testPayload(PacketSize-headerSize, byte(worker+packetIndex))
			raw := buildTestPacket(t, pid, byte(packetIndex&0x0f), AdaptationPayloadOnly, nil, payload)
			stream = append(stream, raw...)
		}
		streams[worker] = stream
	}

	sharedTracker := NewContinuityTracker()
	var wg sync.WaitGroup
	errCh := make(chan error, workers)
	for worker := 0; worker < workers; worker++ {
		wg.Add(1)
		go func(worker int) {
			defer wg.Done()
			result, err := ParseBytes(streams[worker], WithContinuityTracker(sharedTracker))
			if err != nil {
				errCh <- err
				return
			}
			if len(result.Packets) != packetsPerWorker {
				errCh <- fmt.Errorf("worker %d decoded %d packets, want %d",
					worker, len(result.Packets), packetsPerWorker)
				return
			}
			if len(result.Rejections) != 0 {
				errCh <- fmt.Errorf("worker %d saw %d rejections", worker, len(result.Rejections))
			}
		}(worker)
	}
	wg.Wait()
	close(errCh)
	for err := range errCh {
		t.Error(err)
	}
}

func TestConcurrentChunkParsersRace(t *testing.T) {
	stream := buildSegmentationFixture(t)
	var wg sync.WaitGroup
	for worker := 0; worker < 16; worker++ {
		wg.Add(1)
		go func(worker int) {
			defer wg.Done()
			chunks := randomChunks(stream, newDeterministicRNG(int64(worker+100)), 29)
			result := ParseChunks(chunks)
			if len(result.Events) == 0 {
				t.Errorf("worker %d produced no events", worker)
			}
		}(worker)
	}
	wg.Wait()
}
