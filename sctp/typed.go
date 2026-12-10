package sctp

import "encoding/binary"

const (
	dataFixedLength = 12
	initFixedLength = 20
)

// DATA is the fixed portion of a DATA chunk (RFC 4960 section 3.3.1). The
// optional user data and unordered/beginning/ending flags stay accessible via
// the source chunk.
type DATA struct {
	TSN              uint32
	StreamIdentifier uint16
	StreamSequence   uint16
	PayloadProtocol  uint32
	UserData         []byte
}

// ParseDATA parses the fixed DATA header and exposes the user data payload.
func ParseDATA(chunk Chunk) (data DATA, err error) {
	defer recoverError(&err)
	if chunk.Type != ChunkPayloadData {
		return DATA{}, ErrChunkTypeMismatch
	}
	value := chunk.Value
	if len(value) < dataFixedLength {
		return DATA{}, ErrDATATooShort
	}
	return DATA{
		TSN:              binary.BigEndian.Uint32(value[0:]),
		StreamIdentifier: binary.BigEndian.Uint16(value[4:]),
		StreamSequence:   binary.BigEndian.Uint16(value[6:]),
		PayloadProtocol:  binary.BigEndian.Uint32(value[8:]),
		UserData:         value[dataFixedLength:],
	}, nil
}

// Marshal encodes a DATA chunk value.
func (d DATA) Marshal() (value []byte) {
	defer func() {
		if r := recover(); r != nil {
			value = nil
		}
	}()
	value = make([]byte, dataFixedLength+len(d.UserData))
	binary.BigEndian.PutUint32(value[0:], d.TSN)
	binary.BigEndian.PutUint16(value[4:], d.StreamIdentifier)
	binary.BigEndian.PutUint16(value[6:], d.StreamSequence)
	binary.BigEndian.PutUint32(value[8:], d.PayloadProtocol)
	copy(value[dataFixedLength:], d.UserData)
	return value
}

// Chunk wraps the DATA value into a chunk carrying the supplied flags.
func (d DATA) Chunk(flags uint8) Chunk {
	return Chunk{Type: ChunkPayloadData, Flags: flags, Value: d.Marshal()}
}

// INIT is the fixed portion of an INIT or INIT ACK chunk
// (RFC 4960 section 3.3.2/3.3.3). Type-Length-Value parameters remain
// accessible through IterateParameters.
type INIT struct {
	InitiateTag     uint32
	AdvertisedRwnd  uint32
	OutboundStreams uint16
	InboundStreams  uint16
	InitialTSN      uint32
	Parameters      []byte
}

// ParseINIT parses INIT and INIT ACK chunks. Any other chunk type is rejected.
func ParseINIT(chunk Chunk) (init INIT, err error) {
	defer recoverError(&err)
	if chunk.Type != ChunkInit && chunk.Type != ChunkInitAck {
		return INIT{}, ErrChunkTypeMismatch
	}
	value := chunk.Value
	if len(value) < initFixedLength {
		return INIT{}, ErrINITTooShort
	}
	return INIT{
		InitiateTag:     binary.BigEndian.Uint32(value[0:]),
		AdvertisedRwnd:  binary.BigEndian.Uint32(value[4:]),
		OutboundStreams: binary.BigEndian.Uint16(value[8:]),
		InboundStreams:  binary.BigEndian.Uint16(value[10:]),
		InitialTSN:      binary.BigEndian.Uint32(value[12:]),
		Parameters:      value[initFixedLength:],
	}, nil
}

// Marshal encodes the fixed INIT fields followed by the raw TLV parameter area.
func (i INIT) Marshal() (value []byte) {
	defer func() {
		if r := recover(); r != nil {
			value = nil
		}
	}()
	value = make([]byte, initFixedLength+len(i.Parameters))
	binary.BigEndian.PutUint32(value[0:], i.InitiateTag)
	binary.BigEndian.PutUint32(value[4:], i.AdvertisedRwnd)
	binary.BigEndian.PutUint16(value[8:], i.OutboundStreams)
	binary.BigEndian.PutUint16(value[10:], i.InboundStreams)
	binary.BigEndian.PutUint32(value[12:], i.InitialTSN)
	copy(value[initFixedLength:], i.Parameters)
	return value
}

// Chunk wraps the INIT value into a chunk; chunkType must be ChunkInit or
// ChunkInitAck.
func (i INIT) Chunk(chunkType ChunkType, flags uint8) Chunk {
	return Chunk{Type: chunkType, Flags: flags, Value: i.Marshal()}
}
