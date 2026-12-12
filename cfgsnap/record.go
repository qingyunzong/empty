package cfgsnap

import (
	"encoding/binary"
	"errors"
	"hash/crc32"
	"hash/fnv"
)

// Record types stored inside WAL frames.
const (
	recEntry  byte = 1
	recCommit byte = 2
)

const (
	frameHdrSize = 8
	frameMaxSize = 16 << 20 // 16 MiB, guards against corrupt length fields
	maxNameSize  = 1<<16 - 1
	maxValueSize = 1<<32 - 1
)

var (
	errCorruptRecord = errors.New("cfgsnap: corrupt wal record")
	errFrameTooLarge = errors.New("cfgsnap: wal frame exceeds size limit")
)

var crcTable = crc32.MakeTable(crc32.IEEE)

// encodeFrame wraps a record payload (first byte = record type) in a
// self-describing frame:
//
//	uint32 total frame length | uint32 CRC32-IEEE of payload | payload...
//
// The length prefix plus checksum let recovery distinguish a clean record
// boundary from a torn append left by a crashed process.
func encodeFrame(recType byte, payload []byte) []byte {
	frame := make([]byte, frameHdrSize+1+len(payload))
	binary.BigEndian.PutUint32(frame[0:4], uint32(len(frame)))
	crc := crc32.Update(0, crcTable, []byte{recType})
	crc = crc32.Update(crc, crcTable, payload)
	binary.BigEndian.PutUint32(frame[4:8], crc)
	frame[8] = recType
	copy(frame[9:], payload)
	return frame
}

// Entry payload layout:
//
//	byte   op (1=upsert, 2=delete)
//	uint64 revision
//	uint16 namespace length | namespace
//	uint16 key length       | key
//	uint32 value length     | value
//	uint64 FNV-1a digest of every field above
func encodeEntry(rev uint64, e Entry) ([]byte, error) {
	if len(e.Namespace) > maxNameSize || len(e.Key) > maxNameSize || len(e.Value) > maxValueSize {
		return nil, ErrInvalidEntry
	}
	op := byte(1)
	if e.Delete {
		op = 2
	}
	size := 1 + 8 + 2 + len(e.Namespace) + 2 + len(e.Key) + 4 + len(e.Value) + 8
	p := make([]byte, 0, size)
	p = append(p, op)
	p = binary.BigEndian.AppendUint64(p, rev)
	p = binary.BigEndian.AppendUint16(p, uint16(len(e.Namespace)))
	p = append(p, e.Namespace...)
	p = binary.BigEndian.AppendUint16(p, uint16(len(e.Key)))
	p = append(p, e.Key...)
	p = binary.BigEndian.AppendUint32(p, uint32(len(e.Value)))
	p = append(p, e.Value...)

	h := fnv.New64a()
	h.Write(p)
	p = binary.BigEndian.AppendUint64(p, h.Sum64())
	return p, nil
}

func decodeEntry(p []byte) (Entry, uint64, error) {
	var e Entry
	if len(p) < 1+8+2+2+4+8 {
		return e, 0, errCorruptRecord
	}
	digestPos := len(p) - 8
	gotDigest := binary.BigEndian.Uint64(p[digestPos:])
	h := fnv.New64a()
	h.Write(p[:digestPos])
	if h.Sum64() != gotDigest {
		return e, 0, errCorruptRecord
	}

	pos := 0
	op := p[pos]
	pos++
	if op != 1 && op != 2 {
		return e, 0, errCorruptRecord
	}
	e.Delete = op == 2
	rev := binary.BigEndian.Uint64(p[pos:])
	pos += 8

	nsLen := int(binary.BigEndian.Uint16(p[pos:]))
	pos += 2
	if pos+nsLen > digestPos {
		return e, 0, errCorruptRecord
	}
	e.Namespace = string(p[pos : pos+nsLen])
	pos += nsLen

	keyLen := int(binary.BigEndian.Uint16(p[pos:]))
	pos += 2
	if pos+keyLen > digestPos {
		return e, 0, errCorruptRecord
	}
	e.Key = string(p[pos : pos+keyLen])
	pos += keyLen

	valLen := int(binary.BigEndian.Uint32(p[pos:]))
	pos += 4
	if pos+valLen != digestPos {
		return e, 0, errCorruptRecord
	}
	e.Value = append([]byte(nil), p[pos:pos+valLen]...)
	return e, rev, nil
}

// Commit payload layout: uint64 revision | uint32 entry count | uint64 digest.
func encodeCommit(rev uint64, count uint32) []byte {
	p := make([]byte, 0, 8+4+8)
	p = binary.BigEndian.AppendUint64(p, rev)
	p = binary.BigEndian.AppendUint32(p, count)
	h := fnv.New64a()
	h.Write(p)
	p = binary.BigEndian.AppendUint64(p, h.Sum64())
	return p
}

func decodeCommit(p []byte) (uint64, uint32, error) {
	if len(p) != 8+4+8 {
		return 0, 0, errCorruptRecord
	}
	gotDigest := binary.BigEndian.Uint64(p[12:])
	h := fnv.New64a()
	h.Write(p[:12])
	if h.Sum64() != gotDigest {
		return 0, 0, errCorruptRecord
	}
	return binary.BigEndian.Uint64(p[0:8]), binary.BigEndian.Uint32(p[8:12]), nil
}
