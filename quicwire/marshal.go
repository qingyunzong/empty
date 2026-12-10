package quicwire

import "reflect"

// AppendFrame encodes f onto dst and returns the new buffer. Every integer is
// validated against the 62-bit limit and offset+length extents are rechecked,
// so an invalid frame cannot be serialized.
func AppendFrame(dst []byte, f Frame) ([]byte, error) {
	if f == nil || (reflect.ValueOf(f).Kind() == reflect.Ptr && reflect.ValueOf(f).IsNil()) {
		return dst, ErrInvalidFrame
	}
	return f.appendTo(dst)
}

// MarshalFrame encodes f into a freshly allocated buffer.
func MarshalFrame(f Frame) ([]byte, error) {
	return AppendFrame(make([]byte, 0, 64), f)
}

func appendVarint(dst []byte, v uint64) ([]byte, error) {
	return AppendVarInt(dst, v)
}

func appendCounted(dst []byte, payload []byte) ([]byte, error) {
	dst, err := AppendVarInt(dst, uint64(len(payload)))
	if err != nil {
		return dst, err
	}
	return append(dst, payload...), nil
}

func (PaddingFrame) appendTo(dst []byte) ([]byte, error) {
	return append(dst, TypePadding), nil
}

func (PingFrame) appendTo(dst []byte) ([]byte, error) {
	return append(dst, TypePing), nil
}

func (f *ResetStreamFrame) appendTo(dst []byte) ([]byte, error) {
	dst = append(dst, TypeResetStream)
	var err error
	if dst, err = appendVarint(dst, f.StreamID); err != nil {
		return dst, err
	}
	if dst, err = appendVarint(dst, f.AppCode); err != nil {
		return dst, err
	}
	return appendVarint(dst, f.FinalSize)
}

func (f *StopSendingFrame) appendTo(dst []byte) ([]byte, error) {
	dst = append(dst, TypeStopSending)
	var err error
	if dst, err = appendVarint(dst, f.StreamID); err != nil {
		return dst, err
	}
	return appendVarint(dst, f.AppCode)
}

func (f *AckFrame) appendTo(dst []byte) ([]byte, error) {
	if f.FirstAckRange > f.LargestAcked {
		return dst, ErrAckRangeUnderflow
	}
	typ := byte(TypeAck)
	if f.ECNCounts != nil {
		typ = TypeAckECN
	}
	dst = append(dst, typ)
	var err error
	if dst, err = appendVarint(dst, f.LargestAcked); err != nil {
		return dst, err
	}
	if dst, err = appendVarint(dst, f.FirstAckRange); err != nil {
		return dst, err
	}
	if dst, err = appendVarint(dst, uint64(len(f.Ranges))); err != nil {
		return dst, err
	}

	// Re-derive the GAP/Ack Range encoding from the stored End values,
	// rechecking every subtraction so malformed in-memory frames fail loudly.
	prevSmallest := f.LargestAcked - f.FirstAckRange
	for _, r := range f.Ranges {
		// Both fields are legal varints, so their sum cannot wrap uint64
		// (at most 2*(2^62-1)).
		largestOfBlock := r.End + r.AckRange
		if largestOfBlock+1 > prevSmallest {
			return dst, ErrAckRangeUnderflow
		}
		gap := prevSmallest - largestOfBlock - 1
		if dst, err = appendVarint(dst, gap); err != nil {
			return dst, err
		}
		if dst, err = appendVarint(dst, r.AckRange); err != nil {
			return dst, err
		}
		prevSmallest = r.End
	}

	if f.ECNCounts != nil {
		if dst, err = appendVarint(dst, f.ECNCounts.ECT0); err != nil {
			return dst, err
		}
		if dst, err = appendVarint(dst, f.ECNCounts.ECT1); err != nil {
			return dst, err
		}
		dst, err = appendVarint(dst, f.ECNCounts.ECNCE)
	}
	return dst, err
}

func (f *CryptoFrame) appendTo(dst []byte) ([]byte, error) {
	if err := checkOffsetLength(f.Offset, uint64(len(f.Data))); err != nil {
		return dst, err
	}
	dst = append(dst, TypeCrypto)
	var err error
	if dst, err = appendVarint(dst, f.Offset); err != nil {
		return dst, err
	}
	if dst, err = appendVarint(dst, uint64(len(f.Data))); err != nil {
		return dst, err
	}
	return append(dst, f.Data...), nil
}

func (f *NewTokenFrame) appendTo(dst []byte) ([]byte, error) {
	dst = append(dst, TypeNewToken)
	return appendCounted(dst, f.Token)
}

func (f *StreamFrame) appendTo(dst []byte) ([]byte, error) {
	if err := checkOffsetLength(f.Offset, uint64(len(f.Data))); err != nil {
		return dst, err
	}
	typ := byte(TypeStream)
	if f.OffsetPresent || f.Offset != 0 {
		typ |= StreamOff
	}
	if f.LenPresent {
		typ |= StreamLen
	}
	if f.Fin {
		typ |= StreamFin
	}
	dst = append(dst, typ)
	var err error
	if dst, err = appendVarint(dst, f.StreamID); err != nil {
		return dst, err
	}
	if f.OffsetPresent || f.Offset != 0 {
		if dst, err = appendVarint(dst, f.Offset); err != nil {
			return dst, err
		}
	}
	if f.LenPresent {
		if dst, err = appendVarint(dst, uint64(len(f.Data))); err != nil {
			return dst, err
		}
	}
	return append(dst, f.Data...), nil
}

func (f *MaxDataFrame) appendTo(dst []byte) ([]byte, error) {
	dst = append(dst, TypeMaxData)
	return appendVarint(dst, f.MaximumData)
}

func (f *MaxStreamDataFrame) appendTo(dst []byte) ([]byte, error) {
	dst = append(dst, TypeMaxStreamData)
	var err error
	if dst, err = appendVarint(dst, f.StreamID); err != nil {
		return dst, err
	}
	return appendVarint(dst, f.MaximumData)
}

func (f *MaxStreamsFrame) appendTo(dst []byte) ([]byte, error) {
	if f.MaximumStreams > TypeMaxStreamsLimit {
		return dst, ErrInvalidFrame
	}
	if f.Bidi {
		dst = append(dst, TypeMaxStreamsBidi)
	} else {
		dst = append(dst, TypeMaxStreamsUni)
	}
	return appendVarint(dst, f.MaximumStreams)
}

func (f *DataBlockedFrame) appendTo(dst []byte) ([]byte, error) {
	dst = append(dst, TypeDataBlocked)
	return appendVarint(dst, f.MaximumData)
}

func (f *StreamDataBlockedFrame) appendTo(dst []byte) ([]byte, error) {
	dst = append(dst, TypeStreamDataBlocked)
	var err error
	if dst, err = appendVarint(dst, f.StreamID); err != nil {
		return dst, err
	}
	return appendVarint(dst, f.MaximumData)
}

func (f *StreamsBlockedFrame) appendTo(dst []byte) ([]byte, error) {
	if f.MaximumStreams > TypeMaxStreamsLimit {
		return dst, ErrInvalidFrame
	}
	if f.Bidi {
		dst = append(dst, TypeStreamsBlockedBidi)
	} else {
		dst = append(dst, TypeStreamsBlockedUni)
	}
	return appendVarint(dst, f.MaximumStreams)
}

func (f *NewConnectionIDFrame) appendTo(dst []byte) ([]byte, error) {
	if len(f.ConnectionID) < 1 || len(f.ConnectionID) > maxConnectionIDLength {
		return dst, ErrInvalidConnectionID
	}
	if f.RetirePriorTo > f.Sequence {
		return dst, ErrInvalidFrame
	}
	dst = append(dst, TypeNewConnectionID)
	var err error
	if dst, err = appendVarint(dst, f.RetirePriorTo); err != nil {
		return dst, err
	}
	if dst, err = appendVarint(dst, f.Sequence); err != nil {
		return dst, err
	}
	dst = append(dst, byte(len(f.ConnectionID)))
	dst = append(dst, f.ConnectionID...)
	return append(dst, f.StatelessResetToken[:]...), nil
}

func (f *RetireConnectionIDFrame) appendTo(dst []byte) ([]byte, error) {
	dst = append(dst, TypeRetireConnectionID)
	return appendVarint(dst, f.Sequence)
}

func (f *PathChallengeFrame) appendTo(dst []byte) ([]byte, error) {
	dst = append(dst, TypePathChallenge)
	return append(dst, f.Data[:]...), nil
}

func (f *PathResponseFrame) appendTo(dst []byte) ([]byte, error) {
	dst = append(dst, TypePathResponse)
	return append(dst, f.Data[:]...), nil
}

func (f *ConnectionCloseFrame) appendTo(dst []byte) ([]byte, error) {
	if f.Application {
		dst = append(dst, TypeApplicationClose)
	} else {
		dst = append(dst, TypeConnectionClose)
	}
	var err error
	if dst, err = appendVarint(dst, f.Code); err != nil {
		return dst, err
	}
	if !f.Application {
		if dst, err = appendVarint(dst, f.FrameType); err != nil {
			return dst, err
		}
	}
	return appendCounted(dst, f.Reason)
}

func (HandshakeDoneFrame) appendTo(dst []byte) ([]byte, error) {
	return append(dst, TypeHandshakeDone), nil
}
