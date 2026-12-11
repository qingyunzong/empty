package adsb

import (
	"errors"
	"sync"
	"testing"
	"time"
)

func TestCPRWindowPairingAndReorder(t *testing.T) {
	evenFrame, err := DecodeFrame(mustHex(t, cprEvenFrame))
	if err != nil {
		t.Fatal(err)
	}
	oddFrame, err := DecodeFrame(mustHex(t, cprOddFrame))
	if err != nil {
		t.Fatal(err)
	}
	even, err := ParseAirbornePosition(evenFrame)
	if err != nil {
		t.Fatal(err)
	}
	odd, err := ParseAirbornePosition(oddFrame)
	if err != nil {
		t.Fatal(err)
	}

	base := time.Unix(1700000100, 0)
	window := NewCPRWindow()

	even.Time = base
	if pair, err := window.Observe(even); err != nil || pair != nil {
		t.Fatalf("first even should wait: pair=%v err=%v", pair, err)
	}
	if window.BufferedReports() != 1 {
		t.Fatalf("buffered reports = %d", window.BufferedReports())
	}

	odd.Time = base.Add(2 * time.Second)
	pair, err := window.Observe(odd)
	if err != nil || pair == nil {
		t.Fatalf("odd observe should pair: pair=%v err=%v", pair, err)
	}
	if !pair.SelectedOdd || pair.Selected != pair.Odd {
		t.Fatalf("newer odd should be selected: %+v", pair)
	}

	// Out-of-order timestamp arrival: an older odd is already cached, then a
	// newer even arrives. The window must not panic and must select the even.
	window.Reset()
	odd.Time = base
	if _, err := window.Observe(odd); err != nil {
		t.Fatal(err)
	}
	even.Time = base.Add(7 * time.Second)
	pair, err = window.Observe(even)
	if err != nil {
		t.Fatalf("reordered even observe: %v", err)
	}
	if !pair.Reordered || pair.SelectedOdd || pair.Selected != pair.Even {
		t.Fatalf("reordered selection wrong: %+v", pair)
	}

	window.Reset()
	even.Time = base
	odd.Time = base.Add(11 * time.Second)
	if _, err := window.Observe(even); err != nil {
		t.Fatal(err)
	}
	if _, err := window.Observe(odd); !errors.Is(err, ErrCPRTimeWindow) {
		t.Fatalf("window expiry error = %v", err)
	}
}

func TestCPRWindowConcurrent(t *testing.T) {
	evenFrame := mustHex(t, cprEvenFrame)
	oddFrame := mustHex(t, cprOddFrame)
	var wg sync.WaitGroup
	for goroutine := 0; goroutine < 8; goroutine++ {
		wg.Add(1)
		go func(id int) {
			defer wg.Done()
			window := NewCPRWindow()
			for iteration := 0; iteration < 500; iteration++ {
				frame := evenFrame
				if iteration%2 == 1 {
					frame = oddFrame
				}
				decoded, err := DecodeFrame(frame)
				if err != nil {
					t.Errorf("decode: %v", err)
					return
				}
				report, err := ParseAirbornePosition(decoded)
				if err != nil {
					t.Errorf("position: %v", err)
					return
				}
				if _, err := window.Observe(report); err != nil {
					t.Errorf("window observe: %v", err)
					return
				}
			}
		}(goroutine)
	}
	wg.Wait()
}
