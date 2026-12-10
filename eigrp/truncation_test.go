package eigrp

import (
	"errors"
	"math/rand"
	"testing"
)

// TestTruncationEquivalence feeds a final partial frame through every
// fragmentation pattern and asserts every pattern rejects with the same
// truncation sentinel at the same absolute offset after Close.
func TestTruncationEquivalence(t *testing.T) {
	good := validIPv4InternalFrame(1)
	full := validIPv6InternalFrame(2)

	for _, cut := range []int{1, 7, HeaderLen, len(full) - 1} {
		stream := append(append([]byte{}, good...), full[:cut]...)
		feeders := fragmentedFeeders(rand.New(rand.NewSource(int64(cut))), stream)

		var wantOffset int64 = -1
		for fi, feeder := range feeders {
			d := NewDecoder()
			for _, chunk := range feeder {
				if _, err := d.Write(chunk); err != nil {
					t.Fatalf("cut %d feeder %d: write %v", cut, fi, err)
				}
			}
			decoded := 0
			for {
				pkt, err := d.Next()
				if errors.Is(err, ErrNeedMore) {
					break
				}
				if err != nil {
					t.Fatalf("cut %d feeder %d: pre-close error %v", cut, fi, err)
				}
				if pkt != nil {
					decoded++
				}
			}
			if decoded != 1 {
				t.Fatalf("cut %d feeder %d: want 1 good frame, got %d",
					cut, fi, decoded)
			}
			if err := d.Close(); err != nil {
				t.Fatal(err)
			}
			_, err := d.Next()
			var reject *RejectError
			if !errors.As(err, &reject) || !errors.Is(err, ErrTruncated) {
				t.Fatalf("cut %d feeder %d: want truncation, got %v",
					cut, fi, err)
			}
			if fi == 0 {
				wantOffset = reject.Offset
			} else if reject.Offset != wantOffset {
				t.Fatalf("cut %d: offset %d != %d across feeders",
					cut, reject.Offset, wantOffset)
			}
			if wantOffset != int64(len(good)) {
				t.Fatalf("cut %d: truncation offset want %d, got %d",
					cut, len(good), wantOffset)
			}
			if _, err := d.Next(); !errors.As(err, &reject) {
				t.Fatalf("cut %d: expected sticky rejection", cut)
			}
		}
	}
}

// TestWriteOwnsBuffer proves the decoder copies input and never aliases
// the caller's slice, so later mutation cannot poison decoded state.
func TestWriteOwnsBuffer(t *testing.T) {
	frame := validParametersFrame(1)
	d := NewDecoder()
	if _, err := d.Write(frame); err != nil {
		t.Fatal(err)
	}
	for i := range frame {
		frame[i] = 0xff
	}
	pkt, err := d.Next()
	if err != nil {
		t.Fatal(err)
	}
	if pkt.Header.Opcode != OpcodeHello {
		t.Fatal("decoder aliased caller buffer; state was poisoned")
	}
}
