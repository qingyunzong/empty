// Package deletion implements a crash-safe, append-only write-ahead log of
// row-level deletion bitmaps for immutable, compressed row-group blocks.
//
// The package addresses the failure mode where bitmap versions drift out of
// sync with data-block versions across concurrent batch deletes, background
// compaction and power loss, causing deleted rows to "resurrect". It provides
// three guarantees:
//
//   - Durability: every acknowledged delete is fsynced to an append-only,
//     CRC-protected WAL before it becomes visible.
//   - Snapshot isolation: readers obtain an immutable point-in-time view that
//     never blocks writers and never observes a partially applied mutation.
//   - Aligned recovery: after a crash the WAL is replayed only up to the last
//     fully framed, CRC-valid record; torn tails are detected and truncated so
//     the bitmap can never diverge from the durable log.
//
// Deletion is monotone: bits can only be set, never cleared. A bit set once
// stays set across compaction, snapshot and restart, which is the structural
// reason deleted rows can never resurrect as long as the log is the source of
// truth during recovery.
package deletion

import (
	"encoding/binary"
	"hash/crc32"
)

// Record type tags stored in the WAL.
const (
	recDeleteRows   byte = 1 // payload: sorted, deduplicated uint32 row ids
	recDeleteBitmap byte = 2 // payload: packed little-endian bitmap words
	recCheckpointV1 byte = 3 // logical checkpoint boundary marker
)

// walHeader is written once when a WAL file is created. Its fixed size is also
// used as the minimum "good offset" when truncating a torn header.
const (
	walMagic     = uint32(0x44424c31) // "DBL1"
	walHeaderLen = 8                  // magic (4) + version (4)
	walVersion   = uint32(1)
)

// recHeader is the fixed-size binary prefix of every WAL record.
//
//	[0:4]   CRC32(IEEE) over every following byte of the record
//	[4:12]  monotonic sequence number
//	[12]    record type tag
//	[13]    payload encoding flag
//	[14:18] block id length
//	[18:22] payload length
//	[22:30] block version carried by the mutation
const recHeader = 30

var crcTable = crc32.MakeTable(crc32.IEEE)

// encodeWalRecord serializes a single framed record. The returned slice is one
// contiguous allocation so a single Write either lands completely or leaves a
// detectable torn frame at the end of the file.
func encodeWalRecord(rec walRecord) []byte {
	idBytes := []byte(rec.blockID)
	total := recHeader + len(idBytes) + len(rec.payload)
	buf := make([]byte, total)
	binary.BigEndian.PutUint64(buf[4:12], rec.seq)
	buf[12] = rec.typ
	buf[13] = rec.flag
	binary.BigEndian.PutUint32(buf[14:18], uint32(len(idBytes)))
	binary.BigEndian.PutUint32(buf[18:22], uint32(len(rec.payload)))
	binary.BigEndian.PutUint64(buf[22:30], rec.blockVersion)
	copy(buf[recHeader:], idBytes)
	copy(buf[recHeader+len(idBytes):], rec.payload)
	binary.BigEndian.PutUint32(buf[0:4], crc32.Checksum(buf[4:], crcTable))
	return buf
}

// walRecord is the in-memory representation of one WAL frame.
type walRecord struct {
	seq          uint64
	typ          byte
	flag         byte
	blockID      string
	blockVersion uint64
	payload      []byte
}

// decodeWalRecord parses one frame out of buf, which must contain at least the
// fixed header. It returns the consumed length or an error describing why the
// frame is unusable.
func decodeWalRecord(buf []byte) (walRecord, int, error) {
	if len(buf) < recHeader {
		return walRecord{}, 0, errTornRecord
	}
	wantCRC := binary.BigEndian.Uint32(buf[0:4])
	idLen := int(binary.BigEndian.Uint32(buf[14:18]))
	payLen := int(binary.BigEndian.Uint32(buf[18:22]))
	total := recHeader + idLen + payLen
	if total > len(buf) {
		return walRecord{}, 0, errTornRecord
	}
	if got := crc32.Checksum(buf[4:total], crcTable); got != wantCRC {
		return walRecord{}, 0, errCorruptRecord
	}
	rec := walRecord{
		seq:          binary.BigEndian.Uint64(buf[4:12]),
		typ:          buf[12],
		flag:         buf[13],
		blockVersion: binary.BigEndian.Uint64(buf[22:30]),
	}
	rec.blockID = string(buf[recHeader : recHeader+idLen])
	rec.payload = append([]byte(nil), buf[recHeader+idLen:total]...)
	return rec, total, nil
}

// encodeRows packs sorted, deduplicated row ids as a little-endian uint32
// stream. Callers guarantee ordering and uniqueness.
func encodeRows(rows []uint32) []byte {
	buf := make([]byte, 4*len(rows))
	for i, row := range rows {
		binary.LittleEndian.PutUint32(buf[4*i:], row)
	}
	return buf
}

// decodeRows reverses encodeRows.
func decodeRows(payload []byte) ([]uint32, error) {
	if len(payload)%4 != 0 {
		return nil, errCorruptPayload
	}
	rows := make([]uint32, len(payload)/4)
	for i := range rows {
		rows[i] = binary.LittleEndian.Uint32(payload[4*i:])
	}
	return rows, nil
}
