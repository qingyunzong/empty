package ospfv3

import (
	"runtime"
	"sync"
	"testing"
)

func TestConcurrentDecodeAndValidate(t *testing.T) {
	lsaRaw := make([][]byte, 0, 9)
	for _, l := range allLSAFixtures(t) {
		lsaRaw = append(lsaRaw, mustMarshalLSA(t, l))
	}
	packetRaw := make([][]byte, 0, 5)
	for _, p := range allPacketFixtures(t) {
		packetRaw = append(packetRaw, mustMarshalPacket(t, p))
	}

	workers := runtime.GOMAXPROCS(0)
	if workers < 4 {
		workers = 4
	}
	var wg sync.WaitGroup
	errs := make(chan error, workers)
	for w := 0; w < workers; w++ {
		wg.Add(1)
		go func(seed int) {
			defer wg.Done()
			var lsa LSA
			for i := 0; i < 400; i++ {
				l := lsaRaw[(seed+i)%len(lsaRaw)]
				if err := ValidateLSA(l); err != nil {
					errs <- err
					return
				}
				if err := lsa.UnmarshalBinary(l); err != nil {
					errs <- err
					return
				}
				if _, err := lsa.Marshal(); err != nil {
					errs <- err
					return
				}
				p := packetRaw[(seed+i)%len(packetRaw)]
				if err := ValidatePacket(p); err != nil {
					errs <- err
					return
				}
				if _, err := DecodePacket(p); err != nil {
					errs <- err
					return
				}
			}
		}(w)
	}
	wg.Wait()
	close(errs)
	for err := range errs {
		t.Fatal(err)
	}
}
