package sctp

import "encoding/binary"

const (
	sackFixedLength       = 12
	gapAckBlockLength     = 4
	duplicateTSNLength    = 4
	sackChunkHeaderLength = chunkHeaderLength
)

// GapAckBlock is one Gap Ack Block entry of a SACK chunk.
type GapAckBlock struct {
	Start uint16
	End   uint16
}

// SACK is the typed view of a SELECTIVE ACK chunk (RFC 4960 section 3.3.4).
type SACK struct {
	CumulativeTSNAck uint32
	AdvertisedRwnd   uint32
	GapAckBlocks     []GapAckBlock
	DuplicateTSNs    []uint32
}

// ParseSACK parses a chunk as a SACK chunk. Every declared Gap Ack Block and
// Duplicate TSN is checked against the parent chunk boundary before its slice
// is materialized, so an inflated count cannot trigger out-of-bounds reads.
func ParseSACK(chunk Chunk) (sack SACK, err error) {
	defer recoverError(&err)
	if chunk.Type != ChunkSack {
		return SACK{}, ErrSACKNotSACKType
	}
	return parseSACK(chunk.Value)
}

func parseSACK(value []byte) (SACK, error) {
	if len(value) < sackFixedLength {
		return SACK{}, ErrSACKTooShort
	}
	gapCount := int(binary.BigEndian.Uint16(value[8:]))
	dupCount := int(binary.BigEndian.Uint16(value[10:]))
	if gapCount > 0xffff || dupCount > 0xffff {
		return SACK{}, ErrSACKCountTooLarge
	}

	gapBytes := gapCount * gapAckBlockLength
	gapEnd := sackFixedLength + gapBytes
	if gapEnd < sackFixedLength || gapEnd > len(value) {
		return SACK{}, ErrSACKGapBlocksOverflow
	}

	dupBytes := dupCount * duplicateTSNLength
	dupEnd := gapEnd + dupBytes
	if dupEnd < gapEnd || dupEnd > len(value) {
		return SACK{}, ErrSACKDuplicateTSNOverflow
	}
	if dupEnd != len(value) {
		return SACK{}, ErrSACKTrailingBytes
	}

	sack := SACK{
		CumulativeTSNAck: binary.BigEndian.Uint32(value[0:]),
		AdvertisedRwnd:   binary.BigEndian.Uint32(value[4:]),
		GapAckBlocks:     make([]GapAckBlock, gapCount),
		DuplicateTSNs:    make([]uint32, dupCount),
	}
	for i := 0; i < gapCount; i++ {
		base := sackFixedLength + i*gapAckBlockLength
		sack.GapAckBlocks[i] = GapAckBlock{
			Start: binary.BigEndian.Uint16(value[base:]),
			End:   binary.BigEndian.Uint16(value[base+2:]),
		}
	}
	for i := 0; i < dupCount; i++ {
		base := gapEnd + i*duplicateTSNLength
		sack.DuplicateTSNs[i] = binary.BigEndian.Uint32(value[base:])
	}
	return sack, nil
}

// Marshal encodes the SACK value (chunk header excluded) with counts derived
// from the actual slice lengths. Counts are validated against uint16 bounds.
func (s SACK) Marshal() (value []byte, err error) {
	defer recoverError(&err)
	gapCount := len(s.GapAckBlocks)
	dupCount := len(s.DuplicateTSNs)
	if gapCount > 0xffff || dupCount > 0xffff {
		return nil, ErrSACKCountTooLarge
	}
	value = make([]byte, sackFixedLength+gapCount*gapAckBlockLength+dupCount*duplicateTSNLength)
	binary.BigEndian.PutUint32(value[0:], s.CumulativeTSNAck)
	binary.BigEndian.PutUint32(value[4:], s.AdvertisedRwnd)
	binary.BigEndian.PutUint16(value[8:], uint16(gapCount))
	binary.BigEndian.PutUint16(value[10:], uint16(dupCount))
	for i, block := range s.GapAckBlocks {
		base := sackFixedLength + i*gapAckBlockLength
		binary.BigEndian.PutUint16(value[base:], block.Start)
		binary.BigEndian.PutUint16(value[base+2:], block.End)
	}
	for i, tsn := range s.DuplicateTSNs {
		base := sackFixedLength + gapCount*gapAckBlockLength + i*duplicateTSNLength
		binary.BigEndian.PutUint32(value[base:], tsn)
	}
	return value, nil
}

// Chunk encodes the SACK into a Chunk with the supplied flags (RFC 4960
// reserves them and requires zero) and a freshly allocated value.
func (s SACK) Chunk(flags uint8) (chunk Chunk, err error) {
	defer recoverError(&err)
	value, err := s.Marshal()
	if err != nil {
		return Chunk{}, err
	}
	return Chunk{Type: ChunkSack, Flags: flags, Value: value}, nil
}
