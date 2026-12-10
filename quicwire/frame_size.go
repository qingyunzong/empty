package quicwire

// frameNeedsBytes best-effort computes the total wire size the frame header
// promises, including its already-buffered prefix, using only complete varints
// visible in b. It returns (size, true) once the size is known; if a needed
// varint is still missing it returns (0, false). A length field that exceeds
// the reader's budget is reported as an error rather than as "need more data".
func frameNeedsBytes(b []byte, budget int64) (int, bool, error) {
	if len(b) == 0 {
		return 0, false, nil
	}
	typ := b[0]
	pos := 1

	// takeVarint advances pos over one fully present varint.
	takeVarint := func() (uint64, bool) {
		v, n, err := ReadVarInt(b[pos:])
		if err != nil {
			return 0, false
		}
		pos += n
		return v, true
	}
	skip := func(k int) bool {
		if pos+k > len(b) {
			return false
		}
		pos += k
		return true
	}

	switch {
	case typ == TypePadding, typ == TypePing, typ == TypeHandshakeDone:
		return 1, true, nil
	case typ == TypeResetStream:
		for i := 0; i < 3; i++ {
			if _, ok := takeVarint(); !ok {
				return 0, false, nil
			}
		}
		return pos, true, nil
	case typ == TypeStopSending, typ == TypeMaxStreamData,
		typ == TypeStreamDataBlocked:
		for i := 0; i < 2; i++ {
			if _, ok := takeVarint(); !ok {
				return 0, false, nil
			}
		}
		return pos, true, nil
	case typ == TypeMaxData, typ == TypeDataBlocked,
		typ == TypeRetireConnectionID:
		if _, ok := takeVarint(); !ok {
			return 0, false, nil
		}
		return pos, true, nil
	case typ == TypeAck || typ == TypeAckECN:
		// ACK sizes depend on range contents; rely on normal parsing plus the
		// per-range count sanity check there.
		return 0, false, nil
	case typ == TypeCrypto:
		if _, ok := takeVarint(); !ok {
			return 0, false, nil
		}
		length, ok := takeVarint()
		if !ok {
			return 0, false, nil
		}
		total := pos + int(length)
		if int64(total) > budget {
			return 0, true, ErrFrameTooLarge
		}
		return total, true, nil
	case typ == TypeNewToken:
		length, ok := takeVarint()
		if !ok {
			return 0, false, nil
		}
		total := pos + int(length)
		if int64(total) > budget {
			return 0, true, ErrFrameTooLarge
		}
		return total, true, nil
	case typ >= TypeStream && typ <= 0x0f:
		if _, ok := takeVarint(); !ok {
			return 0, false, nil
		}
		if typ&StreamOff != 0 {
			if _, ok := takeVarint(); !ok {
				return 0, false, nil
			}
		}
		if typ&StreamLen == 0 {
			// No Length field: size is bounded by the drain logic itself.
			return 0, false, nil
		}
		length, ok := takeVarint()
		if !ok {
			return 0, false, nil
		}
		total := pos + int(length)
		if int64(total) > budget {
			return 0, true, ErrFrameTooLarge
		}
		return total, true, nil
	case typ == TypeMaxStreamData, typ == TypeStreamDataBlocked,
		typ == TypeMaxStreamsBidi, typ == TypeMaxStreamsUni,
		typ == TypeStreamsBlockedBidi, typ == TypeStreamsBlockedUni:
		return 0, false, nil
	case typ == TypeNewConnectionID:
		if _, ok := takeVarint(); !ok {
			return 0, false, nil
		}
		if _, ok := takeVarint(); !ok {
			return 0, false, nil
		}
		if !skip(1) {
			return 0, false, nil
		}
		cidLen := int(b[pos-1])
		if cidLen < 1 || cidLen > maxConnectionIDLength {
			return 0, true, ErrInvalidConnectionID
		}
		if !skip(cidLen + 16) {
			return 0, false, nil
		}
		return pos, true, nil
	case typ == TypePathChallenge || typ == TypePathResponse:
		if !skip(8) {
			return 0, false, nil
		}
		return pos, true, nil
	case typ == TypeConnectionClose || typ == TypeApplicationClose:
		if _, ok := takeVarint(); !ok {
			return 0, false, nil
		}
		if typ == TypeConnectionClose {
			if _, ok := takeVarint(); !ok {
				return 0, false, nil
			}
		}
		length, ok := takeVarint()
		if !ok {
			return 0, false, nil
		}
		total := pos + int(length)
		if int64(total) > budget {
			return 0, true, ErrFrameTooLarge
		}
		return total, true, nil
	default:
		return 0, true, ErrUnknownFrameType
	}
}
