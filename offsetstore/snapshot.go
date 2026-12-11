package offsetstore

import (
	"encoding/binary"
	"fmt"
	"hash/crc32"
	"os"
	"path/filepath"
)

// Snapshot file layout (all integers little-endian):
//
//	[0:4]  magic 0x5346464F ("OFFS")
//	[4:8]  format version (1)
//	[8:12] entry count (uint32)
//	then per entry: groupLen u32, group, topicLen u32, topic,
//	                partition i32, offset i64
//	last 4 bytes: CRC-32 (IEEE) of all preceding bytes
//
// The snapshot is written to a temp file, fsynced, then atomically
// renamed over the old one, and the directory is fsynced. A crash at any
// point leaves either the old snapshot or the new one intact.
const (
	snapMagic   = 0x5346464F
	snapVersion = 1
)

// writeSnapshotLocked persists the full in-memory state. Caller holds
// walMu, guaranteeing the snapshot covers every record currently in the
// WAL, so the WAL may be truncated immediately afterwards.
func (s *Store) writeSnapshotLocked() error {
	var buf []byte
	buf = binary.LittleEndian.AppendUint32(buf, snapMagic)
	buf = binary.LittleEndian.AppendUint32(buf, snapVersion)
	countPos := len(buf)
	buf = append(buf, 0, 0, 0, 0)

	var count uint32
	for i := range s.shards {
		sh := &s.shards[i]
		sh.mu.RLock()
		for k, v := range sh.entries {
			buf = binary.LittleEndian.AppendUint32(buf, uint32(len(k.group)))
			buf = append(buf, k.group...)
			buf = binary.LittleEndian.AppendUint32(buf, uint32(len(k.topic)))
			buf = append(buf, k.topic...)
			buf = binary.LittleEndian.AppendUint32(buf, uint32(k.partition))
			buf = binary.LittleEndian.AppendUint64(buf, uint64(v.Load()))
			count++
		}
		sh.mu.RUnlock()
	}
	binary.LittleEndian.PutUint32(buf[countPos:countPos+4], count)
	buf = binary.LittleEndian.AppendUint32(buf, crc32.ChecksumIEEE(buf))

	tmp := filepath.Join(s.dir, snapTmpName)
	f, err := os.OpenFile(tmp, os.O_WRONLY|os.O_CREATE|os.O_TRUNC, 0o644)
	if err != nil {
		return fmt.Errorf("offsetstore: create temp snapshot: %w", err)
	}
	if _, err := f.Write(buf); err != nil {
		_ = f.Close()
		return fmt.Errorf("offsetstore: write snapshot: %w", err)
	}
	if err := f.Sync(); err != nil {
		_ = f.Close()
		return fmt.Errorf("offsetstore: sync snapshot: %w", err)
	}
	if err := f.Close(); err != nil {
		return fmt.Errorf("offsetstore: close snapshot: %w", err)
	}
	if err := os.Rename(tmp, filepath.Join(s.dir, snapFileName)); err != nil {
		return fmt.Errorf("offsetstore: rename snapshot: %w", err)
	}
	return syncDir(s.dir)
}

// loadSnapshot loads a previously written snapshot, if any. A missing
// snapshot is not an error; a corrupt one is (it was fsynced and renamed
// atomically, so corruption indicates media failure, not a crash).
func (s *Store) loadSnapshot() error {
	data, err := os.ReadFile(filepath.Join(s.dir, snapFileName))
	if err != nil {
		if os.IsNotExist(err) {
			return nil
		}
		return fmt.Errorf("offsetstore: read snapshot: %w", err)
	}
	if len(data) < 16 {
		return fmt.Errorf("offsetstore: snapshot too short (%d bytes)", len(data))
	}
	body, crc := data[:len(data)-4], binary.LittleEndian.Uint32(data[len(data)-4:])
	if crc32.ChecksumIEEE(body) != crc {
		return fmt.Errorf("offsetstore: snapshot CRC mismatch")
	}
	if binary.LittleEndian.Uint32(body[0:4]) != snapMagic ||
		binary.LittleEndian.Uint32(body[4:8]) != snapVersion {
		return fmt.Errorf("offsetstore: unsupported snapshot format")
	}
	count := binary.LittleEndian.Uint32(body[8:12])
	p := body[12:]
	for i := uint32(0); i < count; i++ {
		if len(p) < 4 {
			return fmt.Errorf("offsetstore: truncated snapshot")
		}
		groupLen := int(binary.LittleEndian.Uint32(p[0:4]))
		p = p[4:]
		if len(p) < groupLen+4 {
			return fmt.Errorf("offsetstore: truncated snapshot")
		}
		group := string(p[:groupLen])
		p = p[groupLen:]
		topicLen := int(binary.LittleEndian.Uint32(p[0:4]))
		p = p[4:]
		if len(p) < topicLen+12 {
			return fmt.Errorf("offsetstore: truncated snapshot")
		}
		topic := string(p[:topicLen])
		p = p[topicLen:]
		partition := int32(binary.LittleEndian.Uint32(p[0:4]))
		offset := int64(binary.LittleEndian.Uint64(p[4:12]))
		p = p[12:]
		s.applyLocked(group, topic, partition, offset)
	}
	if len(p) != 0 {
		return fmt.Errorf("offsetstore: trailing garbage in snapshot")
	}
	return nil
}
