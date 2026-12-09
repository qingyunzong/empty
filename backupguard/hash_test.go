package backupguard

import "testing"

func TestSegmentHashAndCheckpointChain(t *testing.T) {
	payload := []byte("immutable segment payload")
	segment := Segment{Seq: 1, Payload: payload}
	segment.Hash = SegmentHash(segment.Seq, segment.PrevHash, segment.Payload)

	if err := segment.Verify(); err != nil {
		t.Fatalf("valid segment failed verification: %v", err)
	}

	checkpoint, err := InitialCheckpoint().After(segment)
	if err != nil {
		t.Fatalf("checkpoint after genesis segment: %v", err)
	}
	if checkpoint.NextSeq != 2 || checkpoint.LastSeq != 1 || checkpoint.LastHash != segment.Hash {
		t.Fatalf("unexpected checkpoint: %+v", checkpoint)
	}

	tampered := segment.Clone()
	tampered.Payload[0] = 'X'
	if err := tampered.Verify(); err == nil {
		t.Fatal("tampered payload was accepted")
	}

	wrongAnchor := Segment{
		Seq:      2,
		PrevHash: Hash{0xff},
		Payload:  []byte("second"),
	}
	wrongAnchor.Hash = SegmentHash(wrongAnchor.Seq, wrongAnchor.PrevHash, wrongAnchor.Payload)
	if _, err := checkpoint.After(wrongAnchor); err == nil {
		t.Fatal("segment with wrong previous anchor was accepted")
	}

	second := Segment{
		Seq:      2,
		PrevHash: segment.Hash,
		Payload:  []byte("second"),
	}
	second.Hash = SegmentHash(second.Seq, second.PrevHash, second.Payload)
	next, err := checkpoint.After(second)
	if err != nil {
		t.Fatalf("valid chained segment rejected: %v", err)
	}
	if next.LastHash != second.Hash {
		t.Fatal("checkpoint did not store second segment anchor")
	}
}

func TestCheckpointValidation(t *testing.T) {
	valid := Checkpoint{NextSeq: 3, LastSeq: 2, LastHash: Hash{1}}
	if err := valid.Validate(); err != nil {
		t.Fatalf("valid checkpoint rejected: %v", err)
	}

	cases := []Checkpoint{
		{NextSeq: 0},
		{NextSeq: 2, LastSeq: 0},
		{NextSeq: 2, LastSeq: 1, LastHash: Hash{}},
		{NextSeq: 4, LastSeq: 2, LastHash: Hash{1}},
	}
	for index, checkpoint := range cases {
		if err := checkpoint.Validate(); err == nil {
			t.Fatalf("case %d: invalid checkpoint accepted: %+v", index, checkpoint)
		}
	}
}
