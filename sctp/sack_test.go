package sctp

import (
	"errors"
	"testing"
)

func TestMalformedSACK(t *testing.T) {
	base := []byte{
		0, 0, 0, 10,
		0, 0, 1, 0,
		0, 2,
		0, 1,
		0, 1, 0, 2,
	}

	if _, err := parseSACK(base); !errors.Is(err, ErrSACKGapBlocksOverflow) {
		t.Fatalf("gap overflow err = %v", err)
	}

	dupOverflow := append(append([]byte(nil), base...),
		0, 3, 0, 4,
	)
	if _, err := parseSACK(dupOverflow); !errors.Is(err, ErrSACKDuplicateTSNOverflow) {
		t.Fatalf("dup overflow err = %v", err)
	}

	trailing := append(append([]byte(nil), dupOverflow...), 0, 0, 0, 5, 0)
	if _, err := parseSACK(trailing); !errors.Is(err, ErrSACKTrailingBytes) {
		t.Fatalf("trailing err = %v", err)
	}

	exact := append(append([]byte(nil), dupOverflow...), 0, 0, 0, 5)
	sack, err := parseSACK(exact)
	if err != nil {
		t.Fatalf("valid SACK rejected: %v", err)
	}
	if len(sack.GapAckBlocks) != 2 || len(sack.DuplicateTSNs) != 1 ||
		sack.DuplicateTSNs[0] != 5 {
		t.Fatalf("valid SACK mismatch: %+v", sack)
	}

	if _, err := parseSACK(make([]byte, 11)); !errors.Is(err, ErrSACKTooShort) {
		t.Fatalf("short SACK err = %v", err)
	}

	wrongType := Chunk{Type: ChunkHeartbeat, Value: exact}
	if _, err := ParseSACK(wrongType); !errors.Is(err, ErrSACKNotSACKType) {
		t.Fatalf("wrong type err = %v", err)
	}

	reencoded, err := sack.Marshal()
	if err != nil {
		t.Fatalf("sack.Marshal: %v", err)
	}
	if len(reencoded) != len(exact) {
		t.Fatalf("reencoded SACK length %d != %d", len(reencoded), len(exact))
	}
	for i := range exact {
		if reencoded[i] != exact[i] {
			t.Fatalf("reencoded SACK byte %d differs", i)
		}
	}
}

func TestSACKCountOverflow(t *testing.T) {
	// Declares 60000 gap blocks; only the fixed 12 bytes are present.
	value := make([]byte, sackFixedLength)
	value[8] = 0xea
	value[9] = 0x60
	if _, err := parseSACK(value); !errors.Is(err, ErrSACKGapBlocksOverflow) {
		t.Fatalf("huge gap count err = %v", err)
	}
}
