package offsetstore

import (
	"encoding/binary"
	"fmt"
	"hash/crc32"
	"io"
)

// WAL record layout (all integers little-endian):
//
//	[0:4]   payload length (uint32)
//	[4:8]   CRC-32 (IEEE) of payload
//	[8]     format version (1)
//	[9]     op (1 = commit, 2 = reset)
//	[10:18] offset (int64)
//	[18:26] reset timestamp, unix millis (int64, informational)
//	[26:30] partition (int32)
//	[30:34] group length + group bytes
//	...     topic length (uint32) + topic bytes
//
// A record is written with a single write(2) call. On recovery, the first
// record that fails structural or CRC validation — a torn tail from a
// crash mid-write — causes truncation at that point; every record before
// it was fully fsynced and is replayed.
const (
	recordHeaderSize = 8
	walVersion       = 1
	maxRecordSize    = 1 << 20

	opCommit = 1
	opReset  = 2
)

func encodeRecord(buf []byte, op byte, group, topic string, partition int32, offset, ts int64) []byte {
	payloadLen := 2 + 8 + 8 + 4 + 4 + len(group) + 4 + len(topic)
	total := recordHeaderSize + payloadLen
	if cap(buf) < total {
		buf = make([]byte, total)
	}
	buf = buf[:total]
	binary.LittleEndian.PutUint32(buf[0:4], uint32(payloadLen))
	p := buf[recordHeaderSize:]
	p[0] = walVersion
	p[1] = op
	binary.LittleEndian.PutUint64(p[2:10], uint64(offset))
	binary.LittleEndian.PutUint64(p[10:18], uint64(ts))
	binary.LittleEndian.PutUint32(p[18:22], uint32(partition))
	binary.LittleEndian.PutUint32(p[22:26], uint32(len(group)))
	copy(p[26:26+len(group)], group)
	rest := p[26+len(group):]
	binary.LittleEndian.PutUint32(rest[0:4], uint32(len(topic)))
	copy(rest[4:4+len(topic)], topic)
	binary.LittleEndian.PutUint32(buf[4:8], crc32.ChecksumIEEE(p[:payloadLen]))
	return buf
}

// replayWAL scans the WAL from the start, applying every valid record to
// the in-memory table. It stops at the first incomplete or corrupt record
// and truncates the file there, so a crash-torn tail never blocks startup
// and subsequent appends begin at a clean boundary. It returns the size of
// the valid WAL prefix.
func (s *Store) replayWAL() (int64, error) {
	if _, err := s.walFile.Seek(0, io.SeekStart); err != nil {
		return 0, fmt.Errorf("offsetstore: seek wal: %w", err)
	}
	var (
		off     int64
		header  [recordHeaderSize]byte
		payload []byte
	)
	for {
		if _, err := s.walFile.ReadAt(header[:], off); err != nil {
			if err != io.EOF && err != io.ErrUnexpectedEOF {
				return 0, fmt.Errorf("offsetstore: read wal header: %w", err)
			}
			break // clean EOF or torn header
		}
		payloadLen := binary.LittleEndian.Uint32(header[0:4])
		if payloadLen == 0 || payloadLen > maxRecordSize {
			break // corrupt length: torn or garbage tail
		}
		if cap(payload) < int(payloadLen) {
			payload = make([]byte, payloadLen)
		}
		payload = payload[:payloadLen]
		if _, err := s.walFile.ReadAt(payload, off+recordHeaderSize); err != nil {
			break // torn payload
		}
		if crc32.ChecksumIEEE(payload) != binary.LittleEndian.Uint32(header[4:8]) {
			break // CRC mismatch: torn or corrupt tail
		}
		if err := s.applyRecord(payload); err != nil {
			break // unknown version/op: treat as end of valid log
		}
		off += recordHeaderSize + int64(payloadLen)
	}
	if err := s.walFile.Truncate(off); err != nil {
		return 0, fmt.Errorf("offsetstore: truncate torn wal tail: %w", err)
	}
	if _, err := s.walFile.Seek(off, io.SeekStart); err != nil {
		return 0, fmt.Errorf("offsetstore: seek wal after replay: %w", err)
	}
	return off, nil
}

func (s *Store) applyRecord(p []byte) error {
	if len(p) < 26 || p[0] != walVersion {
		return fmt.Errorf("offsetstore: unsupported record")
	}
	op := p[1]
	if op != opCommit && op != opReset {
		return fmt.Errorf("offsetstore: unknown op %d", op)
	}
	offset := int64(binary.LittleEndian.Uint64(p[2:10]))
	partition := int32(binary.LittleEndian.Uint32(p[18:22]))
	groupLen := int(binary.LittleEndian.Uint32(p[22:26]))
	if len(p) < 26+groupLen+4 {
		return fmt.Errorf("offsetstore: malformed record")
	}
	group := string(p[26 : 26+groupLen])
	rest := p[26+groupLen:]
	topicLen := int(binary.LittleEndian.Uint32(rest[0:4]))
	if len(rest) != 4+topicLen {
		return fmt.Errorf("offsetstore: malformed record")
	}
	topic := string(rest[4:])
	s.applyLocked(group, topic, partition, offset)
	return nil
}
