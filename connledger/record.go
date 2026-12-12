package connledger

import (
	"encoding/binary"
	"errors"
	"hash/crc32"
)

// Record type tags stored in the WAL payload header.
const (
	opAcquire byte = 1
	opRelease byte = 2
	opKick    byte = 3
	opLimit   byte = 4
)

// WAL framing constants.
const (
	walMagic   = 0x4C45 // "LE"
	headerSize = 16
)

// Frame layout (all integers little-endian), 16-byte non-overlapping header:
//
//	[0:2]  magic (0x4C45)
//	[2:6]  crc32 of payload
//	[6:10] payload length
//	[10:16] reserved / zero
//	[12:]  payload
//
// Every frame is self-describing and checksummed, so a torn tail write is
// detected deterministically during replay and truncated instead of poisoning
// the recovered state.

var (
	errTruncatedFrame = errors.New("connledger: truncated wal frame")
	errBadMagic       = errors.New("connledger: bad wal magic")
	errBadCRC         = errors.New("connledger: wal frame checksum mismatch")
	errEndOfLog       = errors.New("connledger: end of wal")
)

// frameConn builds a complete checksummed frame for a connection record into
// dst (grown as needed) and returns it. The payload is fully materialized
// before its checksum is computed, and callers copy the result immediately,
// so reusing dst across calls is safe.
func frameConn(dst []byte, op byte, tenant, connID string) []byte {
	payloadLen := 1 + 4 + len(tenant) + 4 + len(connID)
	need := headerSize + payloadLen
	if cap(dst) < need {
		dst = make([]byte, 0, need)
	}
	b := dst[:headerSize]

	b = append(b, op)
	b = binary.LittleEndian.AppendUint32(b, uint32(len(tenant)))
	b = append(b, tenant...)
	b = binary.LittleEndian.AppendUint32(b, uint32(len(connID)))
	b = append(b, connID...)

	payload := b[headerSize:]
	binary.LittleEndian.PutUint16(b[0:2], walMagic)
	binary.LittleEndian.PutUint32(b[2:6], crc32.ChecksumIEEE(payload))
	binary.LittleEndian.PutUint32(b[6:10], uint32(payloadLen))
	return b
}

// frameLimit builds a complete checksummed frame for a limit record into dst.
func frameLimit(dst []byte, tenant string, limit uint64) []byte {
	payloadLen := 1 + 4 + len(tenant) + 8
	need := headerSize + payloadLen
	if cap(dst) < need {
		dst = make([]byte, 0, need)
	}
	b := dst[:headerSize]

	b = append(b, opLimit)
	b = binary.LittleEndian.AppendUint32(b, uint32(len(tenant)))
	b = append(b, tenant...)
	b = binary.LittleEndian.AppendUint64(b, limit)

	payload := b[headerSize:]
	binary.LittleEndian.PutUint16(b[0:2], walMagic)
	binary.LittleEndian.PutUint32(b[2:6], crc32.ChecksumIEEE(payload))
	binary.LittleEndian.PutUint32(b[6:10], uint32(payloadLen))
	return b
}

// frameReader sequentially validates WAL frames out of a byte stream.
type frameReader struct {
	data []byte
	off  int
}

// next returns the next frame payload, or an error at EOF / corruption.
// errTruncatedFrame and errBadMagic at the frame boundary identify a torn
// tail, which callers treat as the end of the durable log.
func (r *frameReader) next() (payload []byte, err error) {
	if len(r.data) == 0 {
		return nil, errEndOfLog
	}
	if r.off >= len(r.data) {
		return nil, errEndOfLog
	}
	if len(r.data)-r.off < headerSize {
		return nil, errTruncatedFrame
	}
	h := r.data[r.off : r.off+headerSize]
	if binary.LittleEndian.Uint16(h[0:2]) != walMagic {
		return nil, errBadMagic
	}
	length := int(binary.LittleEndian.Uint32(h[6:10]))
	end := r.off + headerSize + length
	if length <= 0 || end > len(r.data) {
		return nil, errTruncatedFrame
	}
	payload = r.data[r.off+headerSize : end]
	if crc32.ChecksumIEEE(payload) != binary.LittleEndian.Uint32(h[2:6]) {
		return nil, errBadCRC
	}
	r.off = end
	return payload, nil
}

// decodeConnPayload parses an acquire/release/kick payload.
func decodeConnPayload(p []byte) (op byte, tenant, connID string, err error) {
	if len(p) < 1 {
		return 0, "", "", errTruncatedFrame
	}
	op = p[0]
	tenant, p, err = takeString(p[1:])
	if err != nil {
		return 0, "", "", err
	}
	connID, _, err = takeString(p)
	if err != nil {
		return 0, "", "", err
	}
	return op, tenant, connID, nil
}

// decodeLimitPayload parses a limit-record payload.
func decodeLimitPayload(p []byte) (tenant string, limit uint64, err error) {
	if len(p) < 1 || p[0] != opLimit {
		return "", 0, errBadMagic
	}
	tenant, rest, err := takeString(p[1:])
	if err != nil {
		return "", 0, err
	}
	if len(rest) != 8 {
		return "", 0, errTruncatedFrame
	}
	return tenant, binary.LittleEndian.Uint64(rest), nil
}

func takeString(p []byte) (string, []byte, error) {
	if len(p) < 4 {
		return "", nil, errTruncatedFrame
	}
	n := int(binary.LittleEndian.Uint32(p[:4]))
	p = p[4:]
	if n < 0 || n > len(p) {
		return "", nil, errTruncatedFrame
	}
	// Copy out of the mmap/read buffer: callers retain the string beyond the
	// current replay iteration.
	s := string(p[:n])
	return s, p[n:], nil
}
