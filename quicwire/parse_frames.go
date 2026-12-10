package quicwire

// checkOffsetLength validates STREAM/CRYPTO frame extents against the 62-bit
// varint limit without relying on wrap-around. Both offset and length are
// legal varints at this point, but their sum can still overflow.
func checkOffsetLength(offset, length uint64) error {
	if offset > MaxVarInt || length > MaxVarInt {
		return ErrVarIntTooLarge
	}
	// Equivalent to offset+length > MaxVarInt without an overflowing add.
	if length > MaxVarInt-offset {
		return ErrIntegerOverflow
	}
	return nil
}

func parseResetStream(c *cursor) (Frame, error) {
	id, err := c.varint()
	if err != nil {
		return nil, err
	}
	code, err := c.varint()
	if err != nil {
		return nil, err
	}
	size, err := c.varint()
	if err != nil {
		return nil, err
	}
	return &ResetStreamFrame{StreamID: id, AppCode: code, FinalSize: size}, nil
}

func parseStopSending(c *cursor) (Frame, error) {
	id, err := c.varint()
	if err != nil {
		return nil, err
	}
	code, err := c.varint()
	if err != nil {
		return nil, err
	}
	return &StopSendingFrame{StreamID: id, AppCode: code}, nil
}

func parseAck(c *cursor, typ byte) (Frame, error) {
	largest, err := c.varint()
	if err != nil {
		return nil, err
	}
	firstRange, err := c.varint()
	if err != nil {
		return nil, err
	}
	// RFC 9000 19.3: the smallest packet number of the first range is
	// LargestAcked - FirstAckRange, so FirstAckRange must not exceed it.
	if firstRange > largest {
		return nil, ErrAckRangeUnderflow
	}

	count, err := c.varint()
	if err != nil {
		return nil, err
	}
	// A hostile count cannot force unbounded growth: ackRangeHint caps the
	// initial allocation and every missing range varint returns ErrIncomplete
	// (stream refill) or an error at packet end.
	var ranges []AckRange
	if count > 0 {
		ranges = make([]AckRange, 0, ackRangeHint(count))
	}

	// Smallest packet number immediately below the block decoded so far;
	// starts at the low edge of the first range.
	prevSmallest := largest - firstRange
	for i := uint64(0); i < count; i++ {
		gap, err := c.varint()
		if err != nil {
			return nil, err
		}
		blockLen, err := c.varint()
		if err != nil {
			return nil, err
		}
		// gap+1 packets are skipped below prevSmallest; guard the underflow.
		if gap+1 > prevSmallest {
			return nil, ErrAckRangeUnderflow
		}
		largestOfBlock := prevSmallest - gap - 1
		if blockLen > largestOfBlock {
			return nil, ErrAckRangeUnderflow
		}
		smallest := largestOfBlock - blockLen
		ranges = append(ranges, AckRange{End: smallest, AckRange: blockLen})
		prevSmallest = smallest
	}

	f := &AckFrame{
		LargestAcked:  largest,
		FirstAckRange: firstRange,
		Ranges:        ranges,
	}
	if typ == TypeAckECN {
		ect0, err := c.varint()
		if err != nil {
			return nil, err
		}
		ect1, err := c.varint()
		if err != nil {
			return nil, err
		}
		ecnce, err := c.varint()
		if err != nil {
			return nil, err
		}
		f.ECNCounts = &ECNCounts{ECT0: ect0, ECT1: ect1, ECNCE: ecnce}
	}
	return f, nil
}

func ackRangeHint(count uint64) int {
	if count > 1024 {
		return 1024
	}
	return int(count)
}

func parseCrypto(c *cursor) (Frame, error) {
	offset, err := c.varint()
	if err != nil {
		return nil, err
	}
	length, err := c.varint()
	if err != nil {
		return nil, err
	}
	if err := checkOffsetLength(offset, length); err != nil {
		return nil, err
	}
	data, err := c.takeBytes(int(length))
	if err != nil {
		return nil, err
	}
	return &CryptoFrame{Offset: offset, Data: data}, nil
}

func parseNewToken(c *cursor) (Frame, error) {
	length, err := c.varint()
	if err != nil {
		return nil, err
	}
	token, err := c.takeBytes(int(length))
	if err != nil {
		return nil, err
	}
	return &NewTokenFrame{Token: token}, nil
}

func parseStream(c *cursor, typ byte, packetMode bool) (Frame, error) {
	hasOff := typ&StreamOff != 0
	hasLen := typ&StreamLen != 0
	fin := typ&StreamFin != 0

	id, err := c.varint()
	if err != nil {
		return nil, err
	}
	var offset uint64
	if hasOff {
		offset, err = c.varint()
		if err != nil {
			return nil, err
		}
	}

	f := &StreamFrame{
		StreamID:      id,
		Offset:        offset,
		Fin:           fin,
		LenPresent:    hasLen,
		OffsetPresent: hasOff,
	}
	if hasLen {
		length, err := c.varint()
		if err != nil {
			return nil, err
		}
		if err := checkOffsetLength(offset, length); err != nil {
			return nil, err
		}
		data, err := c.takeBytes(int(length))
		if err != nil {
			return nil, err
		}
		f.Data = data
		return f, nil
	}

	// No Length field: the frame consumes every remaining byte. In stream mode
	// this is handled by StreamReader, which owns the packet boundary.
	if !packetMode {
		return f, nil
	}
	if err := checkOffsetLength(offset, uint64(c.remaining())); err != nil {
		return nil, err
	}
	data, err := c.takeBytes(c.remaining())
	if err != nil {
		return nil, err
	}
	f.Data = data
	return f, nil
}

func parseMaxStreamData(c *cursor) (Frame, error) {
	id, err := c.varint()
	if err != nil {
		return nil, err
	}
	max, err := c.varint()
	if err != nil {
		return nil, err
	}
	return &MaxStreamDataFrame{StreamID: id, MaximumData: max}, nil
}

func parseStreamDataBlocked(c *cursor) (Frame, error) {
	id, err := c.varint()
	if err != nil {
		return nil, err
	}
	max, err := c.varint()
	if err != nil {
		return nil, err
	}
	return &StreamDataBlockedFrame{StreamID: id, MaximumData: max}, nil
}

func parseNewConnectionID(c *cursor) (Frame, error) {
	retire, err := c.varint()
	if err != nil {
		return nil, err
	}
	seq, err := c.varint()
	if err != nil {
		return nil, err
	}
	cidLen, err := c.byte()
	if err != nil {
		return nil, err
	}
	if cidLen < 1 || cidLen > maxConnectionIDLength {
		return nil, ErrInvalidConnectionID
	}
	if retire > seq {
		return nil, ErrInvalidFrame
	}
	cid, err := c.fixedBytes(int(cidLen))
	if err != nil {
		return nil, err
	}
	token, err := c.fixedBytes(16)
	if err != nil {
		return nil, err
	}
	f := &NewConnectionIDFrame{
		RetirePriorTo: retire,
		Sequence:      seq,
		ConnectionID:  append([]byte(nil), cid...),
	}
	copy(f.StatelessResetToken[:], token)
	return f, nil
}

func parsePathChallenge(c *cursor) (Frame, error) {
	data, err := c.fixedBytes(8)
	if err != nil {
		return nil, err
	}
	var f PathChallengeFrame
	copy(f.Data[:], data)
	return &f, nil
}

func parsePathResponse(c *cursor) (Frame, error) {
	data, err := c.fixedBytes(8)
	if err != nil {
		return nil, err
	}
	var f PathResponseFrame
	copy(f.Data[:], data)
	return &f, nil
}

func parseConnectionClose(c *cursor, typ byte) (Frame, error) {
	code, err := c.varint()
	if err != nil {
		return nil, err
	}
	f := &ConnectionCloseFrame{
		Application: typ == TypeApplicationClose,
		Code:        code,
	}
	if !f.Application {
		frameType, err := c.varint()
		if err != nil {
			return nil, err
		}
		f.FrameType = frameType
	}
	reasonLen, err := c.varint()
	if err != nil {
		return nil, err
	}
	reason, err := c.takeBytes(int(reasonLen))
	if err != nil {
		return nil, err
	}
	f.Reason = reason
	return f, nil
}
