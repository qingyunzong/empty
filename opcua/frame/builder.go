package frame

// Convenience constructors for the six supported frame kinds. They set the
// normative MessageType/IsFinal combination so callers cannot build an illegal
// pair by mistake; AppendFrame still re-validates everything.

// NewHello builds a HEL/F frame.
func NewHello(h HelloBody) Frame {
	return Frame{MessageType: TypeHello, ChunkType: ChunkFinal, Hello: &h}
}

// NewAck builds an ACK/F frame.
func NewAck(a AckBody) Frame {
	return Frame{MessageType: TypeAcknowledge, ChunkType: ChunkFinal, Ack: &a}
}

// NewError builds an ERR/F frame.
func NewError(e ErrorBody) Frame {
	return Frame{MessageType: TypeError, ChunkType: ChunkFinal, Error: &e}
}

// NewDataChunk builds a MSG frame. final selects 'F' (single/last chunk) or
// 'C' (intermediate chunk). payload is the service chunk bytes after the
// security token header.
func NewDataChunk(channelID uint32, seq SequenceHeader, tokenID uint32, final bool, payload []byte) Frame {
	chunk := ChunkIntermediate
	if final {
		chunk = ChunkFinal
	}
	return Frame{
		MessageType:     TypeMessage,
		ChunkType:       chunk,
		SecureChannelID: channelID,
		SequenceNumber:  seq.SequenceNumber,
		RequestID:       seq.RequestID,
		SecurityTokenID: tokenID,
		Payload:         payload,
	}
}

// NewAbort builds a MSG/'A' abort frame carrying the normative abort body.
func NewAbort(channelID uint32, seq SequenceHeader, tokenID uint32, code uint32, reason string) Frame {
	return Frame{
		MessageType:     TypeMessage,
		ChunkType:       ChunkAbort,
		SecureChannelID: channelID,
		SequenceNumber:  seq.SequenceNumber,
		RequestID:       seq.RequestID,
		SecurityTokenID: tokenID,
		Abort:           &AbortBody{Code: code, Reason: reason},
	}
}

// NewOpenChannel builds an OPN/F frame with the asymmetric security header.
func NewOpenChannel(channelID uint32, seq SequenceHeader, asym AsymmetricSecurityHeader, payload []byte) Frame {
	a := asym
	return Frame{
		MessageType:     TypeOpenSecureChannel,
		ChunkType:       ChunkFinal,
		SecureChannelID: channelID,
		SequenceNumber:  seq.SequenceNumber,
		RequestID:       seq.RequestID,
		Asym:            &a,
		Payload:         payload,
	}
}

// NewCloseChannel builds a CLO/F frame.
func NewCloseChannel(channelID uint32, seq SequenceHeader, tokenID uint32, payload []byte) Frame {
	return Frame{
		MessageType:     TypeCloseSecureChannel,
		ChunkType:       ChunkFinal,
		SecureChannelID: channelID,
		SequenceNumber:  seq.SequenceNumber,
		RequestID:       seq.RequestID,
		SecurityTokenID: tokenID,
		Payload:         payload,
	}
}
