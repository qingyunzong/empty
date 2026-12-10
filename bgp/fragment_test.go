package bgp

import (
	"math/rand"
	"reflect"
	"testing"
)

// feedAll drains the stream through d in chunks of the given sizes and
// returns every message produced plus the first error encountered.
func feedAll(d *Decoder, data []byte, chunk func(off int) int) ([]Message, error) {
	var msgs []Message
	for off := 0; off < len(data); {
		n := chunk(off)
		if n < 1 {
			n = 1
		}
		if off+n > len(data) {
			n = len(data) - off
		}
		got, err := d.Feed(data[off : off+n])
		msgs = append(msgs, got...)
		if err != nil {
			return msgs, err
		}
		off += n
	}
	return msgs, nil
}

// TestFragmentationEquivalence proves that whole-buffer, random-chunk
// and byte-by-byte delivery of the same stream, including a corrupt
// tail, yield identical messages and an identical rejection point.
func TestFragmentationEquivalence(t *testing.T) {
	good := streamOf(t, sampleOpen(), sampleUpdate(), Keepalive{},
		sampleUpdate(), sampleNotification(), Keepalive{})
	badMarker := hdr(KeepaliveMsg, nil)
	badMarker[7] = 0xfe
	badLength := hdr(KeepaliveMsg, nil)
	badLength[17] = 0xff
	badAttr := hdr(UpdateMsg, []byte{
		0, 0,
		0, 9,
		0x40, 1, 1, 0,
		0x40, 1, 1, 1,
	})
	badPrefix := hdr(UpdateMsg, []byte{
		0, 0, 0, 0,
		200, 1, 2, 3,
	})
	truncated := hdr(UpdateMsg, []byte{0, 0, 0, 4, 0x40, 1})[:HeaderLen+4]
	tails := map[string][]byte{
		"bad marker": badMarker,
		"bad length": badLength,
		"bad attr":   badAttr,
		"bad prefix": badPrefix,
		"truncated":  truncated,
	}
	for name, tail := range tails {
		t.Run(name, func(t *testing.T) {
			stream := append(append([]byte(nil), good...), tail...)
			want, wantErr := feedAll(NewDecoder(), stream, func(int) int { return len(stream) })
			got, gotErr := feedAll(NewDecoder(), stream, func(int) int { return 1 })
			assertSameResult(t, want, wantErr, got, gotErr)
			for seed := int64(0); seed < 8; seed++ {
				rng := rand.New(rand.NewSource(seed))
				got, gotErr := feedAll(NewDecoder(), stream, func(int) int {
					return 1 + rng.Intn(2*len(stream)/3+1)
				})
				assertSameResult(t, want, wantErr, got, gotErr)
			}
		})
	}
}

func assertSameResult(t *testing.T, want []Message, wantErr error, got []Message, gotErr error) {
	t.Helper()
	if !reflect.DeepEqual(want, got) {
		t.Fatalf("message divergence:\n got %d messages %#v\nwant %d messages %#v",
			len(got), got, len(want), want)
	}
	if (wantErr == nil) != (gotErr == nil) {
		t.Fatalf("error divergence: got %v, want %v", gotErr, wantErr)
	}
	if wantErr != nil && wantErr.Error() != gotErr.Error() {
		t.Fatalf("error divergence: got %q, want %q", gotErr, wantErr)
	}
}
