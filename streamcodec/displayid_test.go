package streamcodec

import (
	"bytes"
	"errors"
	"math/rand"
	"testing"
)

// buildDisplayID constructs a valid two-section DisplayID 2.0 structure.
func buildDisplayID(t *testing.T) []byte {
	t.Helper()
	d := &DisplayID{Sections: []Section{
		{
			ProductType: 0x03,
			Blocks: []Block{
				{Tag: 0x01, Revision: 0, Payload: []byte{0x10, 0x20, 0x30}},
				{Tag: 0x22, Revision: 2, Payload: bytes.Repeat([]byte{0xAB}, 17)},
			},
		},
		{
			Extension: true,
			Index:     1,
			Blocks: []Block{
				{Tag: 0x7E, Revision: 1, Payload: []byte{0x01}},
			},
		},
	}}
	b, err := d.Marshal()
	if err != nil {
		t.Fatalf("marshal: %v", err)
	}
	return b
}

func TestParseDisplayIDRoundTrip(t *testing.T) {
	raw := buildDisplayID(t)
	d, err := ParseDisplayID(raw)
	if err != nil {
		t.Fatalf("parse: %v", err)
	}
	if len(d.Sections) != 2 {
		t.Fatalf("sections = %d, want 2", len(d.Sections))
	}
	base := d.Sections[0]
	if base.ProductType != 0x03 || len(base.Blocks) != 2 {
		t.Fatalf("unexpected base section: %+v", base)
	}
	if base.Blocks[1].Revision != 2 || len(base.Blocks[1].Payload) != 17 {
		t.Fatalf("unexpected block: %+v", base.Blocks[1])
	}
	if !d.Sections[1].Extension || d.Sections[1].Index != 1 {
		t.Fatalf("unexpected extension: %+v", d.Sections[1])
	}

	// Byte-exact round trip via retained Raw bytes.
	out, err := d.Marshal()
	if err != nil {
		t.Fatalf("remarshal: %v", err)
	}
	if !bytes.Equal(out, raw) {
		t.Fatalf("round trip mismatch:\n got %x\nwant %x", out, raw)
	}

	// Semantic round trip: re-parse and compare structure.
	d2, err := ParseDisplayID(out)
	if err != nil {
		t.Fatalf("reparse: %v", err)
	}
	if len(d2.Sections) != len(d.Sections) {
		t.Fatalf("section count changed")
	}
}

func TestParseDisplayIDChecksumMismatch(t *testing.T) {
	raw := buildDisplayID(t)
	for _, idx := range []int{0, 5, len(raw) / 2, len(raw) - 1} {
		bad := bytes.Clone(raw)
		bad[idx] ^= 0xFF
		_, err := ParseDisplayID(bad)
		if !errors.Is(err, ErrChecksum) && !errors.Is(err, ErrPayloadOverrun) &&
			!errors.Is(err, ErrReservedBits) && !errors.Is(err, ErrBadPadding) &&
			!errors.Is(err, ErrBadVersion) && !errors.Is(err, ErrBadExtension) {
			t.Fatalf("flip at %d: unexpected error %v", idx, err)
		}
	}
	// Deterministic checksum case: corrupt the checksum byte itself.
	bad := bytes.Clone(raw)
	bad[3+int(raw[1])] ^= 0x01
	if _, err := ParseDisplayID(bad); !errors.Is(err, ErrChecksum) {
		t.Fatalf("want ErrChecksum, got %v", err)
	}
}

func TestParseDisplayIDPayloadOverrun(t *testing.T) {
	raw := buildDisplayID(t)
	// First block header starts at offset 3; inflate its payload length.
	bad := bytes.Clone(raw)
	bad[5] = 0xF0
	if _, err := ParseDisplayID(bad); !errors.Is(err, ErrPayloadOverrun) && !errors.Is(err, ErrChecksum) {
		t.Fatalf("want ErrPayloadOverrun (checksum is checked first), got %v", err)
	}
	// Fix the checksum so the overrun itself is what gets reported.
	var sum byte
	for _, v := range bad[:3+int(bad[1])] {
		sum += v
	}
	bad[3+int(bad[1])] = -sum
	if _, err := ParseDisplayID(bad); !errors.Is(err, ErrPayloadOverrun) {
		t.Fatalf("want ErrPayloadOverrun, got %v", err)
	}
}

func TestParseDisplayIDReservedBits(t *testing.T) {
	raw := buildDisplayID(t)
	bad := bytes.Clone(raw)
	bad[4] = 0x80 // reserved bits of the first block's revision byte
	var sum byte
	for _, v := range bad[:3+int(bad[1])] {
		sum += v
	}
	bad[3+int(bad[1])] = -sum
	if _, err := ParseDisplayID(bad); !errors.Is(err, ErrReservedBits) {
		t.Fatalf("want ErrReservedBits, got %v", err)
	}
}

func TestParseDisplayIDTruncated(t *testing.T) {
	raw := buildDisplayID(t)
	// The base section ends exactly at its declared size; prefixes that cut
	// into a section must fail, while a prefix ending exactly on a section
	// boundary is a valid (shorter) structure.
	baseLen := sectionHeaderSize + int(raw[1]) + 1
	for i := 0; i < len(raw); i++ {
		if i == baseLen {
			continue
		}
		if _, err := ParseDisplayID(raw[:i]); err == nil {
			t.Fatalf("prefix of %d bytes parsed without error", i)
		}
	}
	// Section length byte claims more than remains.
	bad := bytes.Clone(raw)
	bad[1] = 200
	if _, err := ParseDisplayID(bad); !errors.Is(err, ErrTruncated) {
		t.Fatalf("want ErrTruncated, got %v", err)
	}
}

func TestParseDisplayIDBadVersion(t *testing.T) {
	raw := buildDisplayID(t)
	raw[0] = 0x13
	if _, err := ParseDisplayID(raw); !errors.Is(err, ErrBadVersion) {
		t.Fatalf("want ErrBadVersion, got %v", err)
	}
}

func TestParseDisplayIDFuzzNoPanic(t *testing.T) {
	rng := rand.New(rand.NewSource(1))
	for i := 0; i < 20000; i++ {
		n := rng.Intn(600)
		buf := make([]byte, n)
		rng.Read(buf)
		if n > 0 && rng.Intn(2) == 0 {
			buf[0] = DisplayIDVersion20 // reach deeper paths
		}
		_, _ = ParseDisplayID(buf) // must never panic
	}
}

func TestParseDisplayIDDoesNotRetainInput(t *testing.T) {
	raw := buildDisplayID(t)
	d, err := ParseDisplayID(raw)
	if err != nil {
		t.Fatalf("parse: %v", err)
	}
	for i := range raw {
		raw[i] = 0
	}
	out, err := d.Marshal()
	if err != nil {
		t.Fatalf("marshal: %v", err)
	}
	if bytes.Equal(out, raw) {
		t.Fatalf("parsed structure aliases mutated input")
	}
}
