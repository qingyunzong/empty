package smbd

import (
	"reflect"
	"sync"
	"testing"
)

// TestConcurrentDecoders simulates many storage connections being
// audited in parallel. Run with -race to validate memory safety.
func TestConcurrentDecoders(t *testing.T) {
	const conns = 32
	stream := buildMixedStream(t, RoleInitiator, 100)
	respStream := buildMixedStream(t, RoleAcceptor, 100)
	var wg sync.WaitGroup
	errs := make(chan error, conns*2)
	for c := 0; c < conns; c++ {
		wg.Add(2)
		go func() {
			defer wg.Done()
			frames, err := feedInChunks(RoleInitiator, stream, []int{3, 1024, 1, 65536})
			if err != nil {
				errs <- err
				return
			}
			if len(frames) != 101 {
				t.Errorf("initiator: got %d frames, want 101", len(frames))
			}
		}()
		go func() {
			defer wg.Done()
			frames, err := feedInChunks(RoleAcceptor, respStream, []int{1, 1, 4096, 65536})
			if err != nil {
				errs <- err
				return
			}
			if len(frames) != 101 {
				t.Errorf("acceptor: got %d frames, want 101", len(frames))
			}
		}()
	}
	wg.Wait()
	close(errs)
	for err := range errs {
		t.Fatal(err)
	}
	// Independent decoders must not share state: decode the same stream
	// twice and require identical results.
	a, errA := feedInChunks(RoleInitiator, stream, []int{len(stream)})
	b, errB := feedInChunks(RoleInitiator, stream, []int{1})
	if errA != nil || errB != nil {
		t.Fatalf("errA=%v errB=%v", errA, errB)
	}
	if !reflect.DeepEqual(a, b) {
		t.Fatal("identical streams decoded differently")
	}
}
