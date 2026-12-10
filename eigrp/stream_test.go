package eigrp

import (
	"bytes"
	"errors"
	"fmt"
	"io"
	"math/rand"
	"sync"
	"testing"
)

// event captures one Next() outcome in a comparable form. Rejection
// offsets and reasons must be identical regardless of fragmentation.
type event struct {
	kind   string // "ok", "reject", "eof"
	frame  []byte // encoded frame for ok events
	offset int64
	err    error
}

func drive(feeder [][]byte, closeAtEnd bool) ([]event, error) {
	d := NewDecoder()
	var events []event
	for _, chunk := range feeder {
		if _, err := d.Write(chunk); err != nil {
			return nil, err
		}
		for {
			pkt, err := d.Next()
			if errors.Is(err, ErrNeedMore) {
				break
			}
			if err == io.EOF {
				// Clean drain mid-feeding; terminal EOF is handled below.
				break
			}
			if err != nil {
				var reject *RejectError
				if !errors.As(err, &reject) {
					return nil, fmt.Errorf("unexpected error type: %w", err)
				}
				events = append(events, event{
					kind: "reject", offset: reject.Offset, err: reject.Err,
				})
				return events, nil
			}
			raw, err := pkt.Marshal()
			if err != nil {
				return nil, err
			}
			events = append(events, event{kind: "ok", frame: raw})
		}
	}
	if closeAtEnd {
		if err := d.Close(); err != nil {
			return nil, err
		}
		pkt, err := d.Next()
		switch {
		case err == nil:
			raw, _ := pkt.Marshal()
			events = append(events, event{kind: "ok", frame: raw})
		case err == io.EOF:
			events = append(events, event{kind: "eof"})
		default:
			var reject *RejectError
			if errors.As(err, &reject) {
				events = append(events, event{
					kind: "reject", offset: reject.Offset, err: reject.Err,
				})
			} else {
				return nil, err
			}
		}
	}
	return events, nil
}

func TestFragmentationEquivalenceValidStream(t *testing.T) {
	var stream []byte
	frames := validStream()
	for _, f := range frames {
		stream = append(stream, f...)
	}

	rng := rand.New(rand.NewSource(42))
	feeders := fragmentedFeeders(rng, stream)
	reference, err := drive(feeders[0], true)
	if err != nil {
		t.Fatal(err)
	}
	if len(reference) != len(frames)+1 { // frames + final EOF
		t.Fatalf("want %d events, got %d", len(frames)+1, len(reference))
	}

	for i, feeder := range feeders {
		got, err := drive(feeder, true)
		if err != nil {
			t.Fatalf("feeder %d: %v", i, err)
		}
		if !eventsEqual(reference, got) {
			t.Fatalf("feeder %d diverged from whole-packet reference\nref=%v\ngot=%v",
				i, reference, got)
		}
	}
}

func TestFragmentationEquivalenceWithRejection(t *testing.T) {
	good1 := validParametersFrame(1)
	bad := validIPv4InternalFrame(2)
	bad[45] = 33 // illegal IPv4 prefix length
	bad = withChecksum(bad)
	good2 := validIPv6InternalFrame(3)

	stream := bytes.Join([][]byte{good1, bad, good2}, nil)
	rng := rand.New(rand.NewSource(7))
	feeders := fragmentedFeeders(rng, stream)

	var reference []event
	for i, feeder := range feeders {
		got, err := drive(feeder, false)
		if err != nil {
			t.Fatalf("feeder %d: %v", i, err)
		}
		// First event must be the decoded good1 frame; the rejection must
		// then land at the exact same absolute offset for every feeder.
		if len(got) != 2 {
			t.Fatalf("feeder %d: want 2 events, got %d", i, len(got))
		}
		if got[0].kind != "ok" || !bytes.Equal(got[0].frame, good1) {
			t.Fatalf("feeder %d: first event mismatch", i)
		}
		if got[1].kind != "reject" ||
			got[1].offset != int64(len(good1)) ||
			!errors.Is(got[1].err, ErrPrefixLength) {
			t.Fatalf("feeder %d: rejection mismatch: %+v", i, got[1])
		}
		if i == 0 {
			reference = got
			continue
		}
		if !eventsEqual(reference, got) {
			t.Fatalf("feeder %d diverged: %+v vs %+v", i, reference, got)
		}
	}
}

func TestHalfPacketTruncation(t *testing.T) {
	frame := validParametersFrame(1)
	for _, cut := range []int{1, 5, 19, 20, 21, len(frame) - 1} {
		d := NewDecoder()
		if _, err := d.Write(frame[:cut]); err != nil {
			t.Fatalf("cut %d: write: %v", cut, err)
		}
		if pkt, err := d.Next(); !errors.Is(err, ErrNeedMore) || pkt != nil {
			t.Fatalf("cut %d: want ErrNeedMore, got %v", cut, err)
		}
		if err := d.Close(); err != nil {
			t.Fatal(err)
		}
		_, err := d.Next()
		var reject *RejectError
		if !errors.As(err, &reject) || !errors.Is(err, ErrTruncated) || reject.Offset != 0 {
			t.Fatalf("cut %d: want truncation reject at 0, got %v", cut, err)
		}
		// Sticky: decoder stays broken until Reset.
		var sticky *RejectError
		if _, err := d.Next(); !errors.As(err, &sticky) {
			t.Fatalf("cut %d: rejection should be sticky", cut)
		}
		d.Reset()
		if _, err := d.Write(frame); err != nil {
			t.Fatal(err)
		}
		pkt, err := d.Next()
		if err != nil || pkt == nil {
			t.Fatalf("cut %d: decode after reset failed: %v", cut, err)
		}
	}
}

func TestMemoryCeilingEnforced(t *testing.T) {
	frame := validParametersFrame(1)
	d := NewDecoderWithMemory(HeaderLen + 4) // room only for a bare header
	if d.MaxMemory() != HeaderLen+4 {
		t.Fatal("memory ceiling not configured")
	}
	if _, err := d.Write(frame[:HeaderLen]); err != nil {
		t.Fatalf("header write should fit: %v", err)
	}
	_, err := d.Write(frame[HeaderLen:])
	var reject *RejectError
	if !errors.As(err, &reject) || !errors.Is(err, ErrMemoryLimit) {
		t.Fatalf("want ErrMemoryLimit, got %v", err)
	}
	if d.Buffered() > d.MaxMemory() {
		t.Fatalf("buffered %d exceeds ceiling %d", d.Buffered(), d.MaxMemory())
	}

	// Large single writes must be refused without growing the buffer.
	d2 := NewDecoderWithMemory(64)
	big := make([]byte, 65)
	if _, err := d2.Write(big); !errors.Is(err, ErrMemoryLimit) {
		t.Fatalf("oversized write: want ErrMemoryLimit, got %v", err)
	}
	if d2.Buffered() != 0 {
		t.Fatal("refused write must not buffer any bytes")
	}

	// Default ceiling is four MiB.
	if NewDecoder().MaxMemory() != DefaultMaxMemory {
		t.Fatal("default memory ceiling mismatch")
	}
}

func TestConcurrentDecodersMultipleAS(t *testing.T) {
	const goroutines = 32
	streams := make([][]byte, goroutines)
	for g := 0; g < goroutines; g++ {
		var s []byte
		for i := 0; i < 50; i++ {
			f := validIPv4InternalFrame(uint32(g*1000 + i))
			s = append(s, f...)
		}
		streams[g] = s
	}

	var wg sync.WaitGroup
	errCh := make(chan error, goroutines)
	for g := 0; g < goroutines; g++ {
		wg.Add(1)
		go func(g int) {
			defer wg.Done()
			rng := rand.New(rand.NewSource(int64(g)))
			feeder := fragmentedFeeders(rng, streams[g])[g%3]
			d := NewDecoder()
			decoded := 0
			for _, chunk := range feeder {
				if _, err := d.Write(chunk); err != nil {
					errCh <- err
					return
				}
				for {
					pkt, err := d.Next()
					if errors.Is(err, ErrNeedMore) || err == io.EOF {
						break
					}
					if err != nil {
						errCh <- err
						return
					}
					if pkt.Header.ASNumber == 0 {
						errCh <- errors.New("zero AS number decoded")
						return
					}
					if _, err := pkt.Marshal(); err != nil {
						errCh <- err
						return
					}
					decoded++
				}
			}
			if decoded != 50 {
				errCh <- fmt.Errorf("goroutine %d decoded %d frames", g, decoded)
			}
		}(g)
	}
	wg.Wait()
	close(errCh)
	for err := range errCh {
		t.Fatal(err)
	}
}

func TestStickyRejectionPosition(t *testing.T) {
	good := validSoftwareFrame(1)
	bad := validParametersFrame(2)
	bad[0] = 9 // invalid version

	stream := bytes.Join([][]byte{good, bad}, nil)
	d := NewDecoder()
	if _, err := d.Write(stream); err != nil {
		t.Fatal(err)
	}
	pkt, err := d.Next()
	if err != nil || pkt == nil {
		t.Fatalf("first frame: %v", err)
	}
	_, err = d.Next()
	var reject *RejectError
	if !errors.As(err, &reject) {
		t.Fatalf("want RejectError, got %v", err)
	}
	if reject.Offset != int64(len(good)) {
		t.Fatalf("offset: want %d, got %d", len(good), reject.Offset)
	}
	if !errors.Is(err, ErrInvalidVersion) {
		t.Fatalf("want ErrInvalidVersion, got %v", err)
	}
}

func eventsEqual(a, b []event) bool {
	if len(a) != len(b) {
		return false
	}
	for i := range a {
		if a[i].kind != b[i].kind || a[i].offset != b[i].offset {
			return false
		}
		if !errors.Is(a[i].err, b[i].err) || !errors.Is(b[i].err, a[i].err) {
			return false
		}
		if !bytes.Equal(a[i].frame, b[i].frame) {
			return false
		}
	}
	return true
}
