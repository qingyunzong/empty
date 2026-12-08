package nfs4

import (
	"bytes"
	"fmt"

	"prescreen.local/ps-ffec415cd7/xdr"
)

const (
	// StateIDOtherSize is NFS4_STATEID_OTHER_SIZE.
	StateIDOtherSize = 12

	// StateIDAnonymousSeqID is the seqid component of STATEID4_ANONYMOUS.
	StateIDAnonymousSeqID uint32 = 0
	// StateIDAllSeqID is the seqid component of STATEID4_ALL.
	StateIDAllSeqID uint32 = ^uint32(0)
)

var (
	// StateIDAnonymous is the all-zero anonymous stateid.
	StateIDAnonymous = StateID{SeqID: 0, Other: [StateIDOtherSize]byte{}}
	// StateIDAll is the protocol special all-state stateid.
	StateIDAll = StateID{
		SeqID: StateIDAllSeqID,
		Other: [StateIDOtherSize]byte{0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff},
	}
)

// StateID is NFSv4 stateid4: a sequence number and twelve opaque bytes.
// The wire size is exactly sixteen bytes and both fields are naturally aligned.
type StateID struct {
	SeqID uint32
	Other [StateIDOtherSize]byte
}

// DecodeStateID reads stateid4 from r and copies the opaque component into a
// value rather than retaining a packet sub-slice.
func DecodeStateID(r *xdr.Reader) (StateID, error) {
	var stateID StateID
	seqID, err := r.ReadUint32()
	if err != nil {
		return stateID, fmt.Errorf("decode stateid seqid: %w", err)
	}
	other, err := r.ReadFixedOpaque(StateIDOtherSize)
	if err != nil {
		return stateID, fmt.Errorf("decode stateid other: %w", err)
	}
	copy(stateID.Other[:], other)
	stateID.SeqID = seqID
	return stateID, nil
}

// EncodeXDR writes stateid4.
func (s StateID) EncodeXDR(w *xdr.Writer) {
	w.WriteUint32(s.SeqID)
	w.WriteFixedOpaque(s.Other[:])
}

// Bytes returns the canonical big-endian XDR representation.
func (s StateID) Bytes() []byte {
	w := xdr.NewWriterSize(StateIDOtherSize + 4)
	s.EncodeXDR(w)
	return w.Bytes()
}

// IsAnonymous reports the all-zero STATEID4_ANONYMOUS special value.
func (s StateID) IsAnonymous() bool {
	return s.SeqID == 0 && bytes.Equal(s.Other[:], StateIDAnonymous.Other[:])
}

// IsAll reports the STATEID4_ALL special value.
func (s StateID) IsAll() bool {
	return s == StateIDAll
}

// Equal reports whether two state IDs are identical.
func (s StateID) Equal(other StateID) bool { return s == other }
