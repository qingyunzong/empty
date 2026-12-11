package delayidx

import (
	"encoding/binary"
	"hash/crc32"
)

const (
	walVersion      = 2
	snapshotVersion = 2

	walHeaderSize      = 64
	recordHeaderSize   = 32
	snapshotHeaderSize = 64
)

const (
	opSchedule uint8 = 1
	opCancel   uint8 = 2
	opAckBatch uint8 = 3
)

var (
	walMagic      = [8]byte{'P', 'D', 'X', 'W', 'A', 'L', '1', 0}
	snapshotMagic = [8]byte{'P', 'D', 'X', 'S', 'N', 'P', '1', 0}
	manifestMagic = [8]byte{'P', 'D', 'X', 'M', 'A', 'N', '1', 0}
	crcTable      = crc32.MakeTable(crc32.Castagnoli)
)

// recordPrefix is the fixed portion of an operation record.
//
//	0  crc32c (over bytes 4..total)
//	4  total length (including this header)
//	8  op
//	9  flags
//	10 key length
//	12 payload length
//	16 sequence number (LSN)
//	24 due (unix nanoseconds)
type recordPrefix struct {
	total      uint32
	op         uint8
	keyLen     uint16
	payloadLen uint32
	lsn        uint64
	due        int64
}

func putWALHeader(dst []byte, gen, baseLSN uint64) {
	for i := range dst[:walHeaderSize] {
		dst[i] = 0
	}
	copy(dst[0:8], walMagic[:])
	binary.LittleEndian.PutUint32(dst[8:12], walVersion)
	binary.LittleEndian.PutUint64(dst[16:24], baseLSN)
	binary.LittleEndian.PutUint64(dst[24:32], gen)
	binary.LittleEndian.PutUint32(dst[12:16], crc32.Checksum(dst[0:12], crcTable)^crc32.Checksum(dst[16:32], crcTable))
}

func validWALHeader(data []byte, gen, baseLSN uint64) bool {
	if len(data) < walHeaderSize {
		return false
	}
	if string(data[0:8]) != string(walMagic[:]) {
		return false
	}
	if binary.LittleEndian.Uint32(data[8:12]) != walVersion {
		return false
	}
	want := crc32.Checksum(data[0:12], crcTable) ^ crc32.Checksum(data[16:32], crcTable)
	if binary.LittleEndian.Uint32(data[12:16]) != want {
		return false
	}
	if gen != 0 && binary.LittleEndian.Uint64(data[24:32]) != gen {
		return false
	}
	if baseLSN != 0 && binary.LittleEndian.Uint64(data[16:24]) != baseLSN {
		return false
	}
	return true
}

func encodeScheduleRecord(dst []byte, lsn uint64, due int64, id string, payload []byte) []byte {
	keyLen := len(id)
	total := recordHeaderSize + keyLen + len(payload)
	if cap(dst) < total {
		dst = make([]byte, total)
	} else {
		dst = dst[:total]
	}
	dst[8] = opSchedule
	dst[9] = 0
	binary.LittleEndian.PutUint16(dst[10:12], uint16(keyLen))
	binary.LittleEndian.PutUint32(dst[12:16], uint32(len(payload)))
	binary.LittleEndian.PutUint64(dst[16:24], lsn)
	binary.LittleEndian.PutUint64(dst[24:32], uint64(due))
	binary.LittleEndian.PutUint32(dst[4:8], uint32(total))
	copy(dst[recordHeaderSize:], id)
	copy(dst[recordHeaderSize+keyLen:], payload)
	crc := crc32.Checksum(dst[4:], crcTable)
	binary.LittleEndian.PutUint32(dst[0:4], crc)
	return dst
}

func encodeCancelRecord(dst []byte, lsn uint64, targetRev uint64, id string) []byte {
	keyLen := len(id)
	total := recordHeaderSize + keyLen
	if cap(dst) < total {
		dst = make([]byte, total)
	} else {
		dst = dst[:total]
	}
	dst[8] = opCancel
	dst[9] = 0
	binary.LittleEndian.PutUint16(dst[10:12], uint16(keyLen))
	binary.LittleEndian.PutUint32(dst[12:16], 0)
	binary.LittleEndian.PutUint64(dst[16:24], lsn)
	binary.LittleEndian.PutUint64(dst[24:32], targetRev)
	binary.LittleEndian.PutUint32(dst[4:8], uint32(total))
	copy(dst[recordHeaderSize:], id)
	crc := crc32.Checksum(dst[4:], crcTable)
	binary.LittleEndian.PutUint32(dst[0:4], crc)
	return dst
}

type ackItem struct {
	rev uint64
	id  string
}

func encodeAckRecord(dst []byte, lsn uint64, items []ackItem) []byte {
	payloadLen := 4
	for _, it := range items {
		payloadLen += 8 + 2 + len(it.id)
	}
	total := recordHeaderSize + payloadLen
	if cap(dst) < total {
		dst = make([]byte, total)
	} else {
		dst = dst[:total]
	}
	dst[8] = opAckBatch
	dst[9] = 0
	binary.LittleEndian.PutUint16(dst[10:12], 0)
	binary.LittleEndian.PutUint32(dst[12:16], uint32(payloadLen))
	binary.LittleEndian.PutUint64(dst[16:24], lsn)
	binary.LittleEndian.PutUint64(dst[24:32], 0)
	binary.LittleEndian.PutUint32(dst[4:8], uint32(total))
	off := recordHeaderSize
	binary.LittleEndian.PutUint32(dst[off:off+4], uint32(len(items)))
	off += 4
	for _, it := range items {
		binary.LittleEndian.PutUint64(dst[off:off+8], it.rev)
		off += 8
		binary.LittleEndian.PutUint16(dst[off:off+2], uint16(len(it.id)))
		off += 2
		copy(dst[off:], it.id)
		off += len(it.id)
	}
	crc := crc32.Checksum(dst[4:], crcTable)
	binary.LittleEndian.PutUint32(dst[0:4], crc)
	return dst
}

func decodeRecord(data []byte, max int) (recordPrefix, []byte, bool) {
	if len(data) < recordHeaderSize {
		return recordPrefix{}, nil, false
	}
	total := binary.LittleEndian.Uint32(data[4:8])
	if total < recordHeaderSize || int(total) > max || uint64(total) > uint64(len(data)) {
		return recordPrefix{}, nil, false
	}
	body := data[4:total]
	if crc32.Checksum(body, crcTable) != binary.LittleEndian.Uint32(data[0:4]) {
		return recordPrefix{}, nil, false
	}
	r := recordPrefix{
		total:      total,
		op:         data[8],
		keyLen:     binary.LittleEndian.Uint16(data[10:12]),
		payloadLen: binary.LittleEndian.Uint32(data[12:16]),
		lsn:        binary.LittleEndian.Uint64(data[16:24]),
		due:        int64(binary.LittleEndian.Uint64(data[24:32])),
	}
	need := recordHeaderSize + int(r.keyLen) + int(r.payloadLen)
	if need != int(total) {
		return recordPrefix{}, nil, false
	}
	if r.op != opSchedule && r.op != opCancel && r.op != opAckBatch {
		return recordPrefix{}, nil, false
	}
	return r, data[recordHeaderSize:total], true
}
