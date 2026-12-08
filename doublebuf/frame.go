package doublebuf

import (
	"encoding/binary"
	"errors"
	"hash/crc32"
)

// On-disk frame layout (all integers big-endian):
//
//	magic       4 bytes  "DBUF"
//	batchID     8 bytes
//	firstLSN    8 bytes
//	recordCount 4 bytes
//	payloadLen  4 bytes
//	payload     payloadLen bytes
//	crc32       4 bytes (IEEE, over every preceding byte of the frame)
//
// The payload is a concatenation of self-describing records:
//
//	lsn     8 bytes
//	keyLen  2 bytes
//	valLen  4 bytes
//	key     keyLen bytes
//	value   valLen bytes
//
// A power loss can only tear the final frame of a file. The scanner stops at
// the first incomplete or checksum-mismatched frame, so all previously synced
// frames remain recoverable.
const (
	frameMagic      = "DBUF"
	frameHeaderSize = 4 + 8 + 8 + 4 + 4
	recordOverhead  = 8 + 2 + 4
	maxKeyLen       = 1<<16 - 1
	maxValLen       = 1<<32 - 1
)

// Record is one acknowledged write.
type Record struct {
	LSN uint64
	Key string
	Val []byte
}

func recordSize(key string, val []byte) int64 {
	return int64(recordOverhead + len(key) + len(val))
}

func encodePayload(recs []Record) ([]byte, error) {
	total := 0
	for _, r := range recs {
		if len(r.Key) > maxKeyLen {
			return nil, ErrKeyTooLarge
		}
		if len(r.Val) > maxValLen {
			return nil, ErrValueTooLarge
		}
		total += recordOverhead + len(r.Key) + len(r.Val)
	}
	out := make([]byte, 0, total)
	var (
		tmp8 [8]byte
		tmp2 [2]byte
		tmp4 [4]byte
	)
	for _, r := range recs {
		binary.BigEndian.PutUint64(tmp8[:], r.LSN)
		out = append(out, tmp8[:]...)
		binary.BigEndian.PutUint16(tmp2[:], uint16(len(r.Key)))
		binary.BigEndian.PutUint32(tmp4[:], uint32(len(r.Val)))
		out = append(out, tmp2[:]...)
		out = append(out, tmp4[:]...)
		out = append(out, r.Key...)
		out = append(out, r.Val...)
	}
	return out, nil
}

func encodeFrame(b *batch) ([]byte, error) {
	payload, err := encodePayload(b.recs)
	if err != nil {
		return nil, err
	}
	frame := make([]byte, 0, frameHeaderSize+len(payload)+4)
	var tmp [8]byte
	frame = append(frame, frameMagic...)
	binary.BigEndian.PutUint64(tmp[:], b.id)
	frame = append(frame, tmp[:]...)
	binary.BigEndian.PutUint64(tmp[:], b.firstLSN)
	frame = append(frame, tmp[:]...)
	binary.BigEndian.PutUint32(tmp[:4], uint32(len(b.recs)))
	frame = append(frame, tmp[:4]...)
	binary.BigEndian.PutUint32(tmp[:4], uint32(len(payload)))
	frame = append(frame, tmp[:4]...)
	frame = append(frame, payload...)
	checksum := crc32.ChecksumIEEE(frame)
	binary.BigEndian.PutUint32(tmp[:4], checksum)
	frame = append(frame, tmp[:4]...)
	return frame, nil
}

type parsedFrame struct {
	batchID  uint64
	firstLSN uint64
	recs     []Record
}

var errFrameTorn = errors.New("doublebuf: torn or corrupt frame")

// scanFrames parses every intact frame from data. It returns the parsed
// frames and the number of consumed bytes; a trailing remainder (or a
// checksum failure at the current offset) marks a torn tail that recovery
// must discard.
func scanFrames(data []byte) ([]parsedFrame, int, error) {
	var frames []parsedFrame
	off := 0
	for off+frameHeaderSize <= len(data) {
		if string(data[off:off+4]) != frameMagic {
			return frames, off, errFrameTorn
		}
		batchID := binary.BigEndian.Uint64(data[off+4:])
		firstLSN := binary.BigEndian.Uint64(data[off+12:])
		count := binary.BigEndian.Uint32(data[off+20:])
		payloadLen := int(binary.BigEndian.Uint32(data[off+24:]))
		end := off + frameHeaderSize + payloadLen + 4
		if end > len(data) {
			return frames, off, errFrameTorn
		}
		body := data[off : end-4]
		wantCRC := binary.BigEndian.Uint32(data[end-4:])
		if crc32.ChecksumIEEE(body) != wantCRC {
			return frames, off, errFrameTorn
		}
		recs, err := decodePayload(data[off+frameHeaderSize:off+frameHeaderSize+payloadLen], count)
		if err != nil {
			return frames, off, err
		}
		frames = append(frames, parsedFrame{batchID: batchID, firstLSN: firstLSN, recs: recs})
		off = end
	}
	return frames, off, nil
}

func decodePayload(payload []byte, count uint32) ([]Record, error) {
	recs := make([]Record, 0, count)
	pos := 0
	for i := uint32(0); i < count; i++ {
		if pos+recordOverhead > len(payload) {
			return nil, errFrameTorn
		}
		lsn := binary.BigEndian.Uint64(payload[pos:])
		keyLen := int(binary.BigEndian.Uint16(payload[pos+8:]))
		valLen := int(binary.BigEndian.Uint32(payload[pos+10 : pos+14]))
		pos += recordOverhead
		if pos+keyLen+valLen > len(payload) {
			return nil, errFrameTorn
		}
		key := string(payload[pos : pos+keyLen])
		pos += keyLen
		val := append([]byte(nil), payload[pos:pos+valLen]...)
		pos += valLen
		recs = append(recs, Record{LSN: lsn, Key: key, Val: val})
	}
	if pos != len(payload) {
		return nil, errFrameTorn
	}
	return recs, nil
}
