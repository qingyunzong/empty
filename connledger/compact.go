package connledger

import (
	"encoding/binary"
	"errors"
	"hash/crc32"
	"os"
	"sort"
)

const (
	snapshotMagic   = 0x534E4150 // "SNAP"
	snapshotVersion = 1
	snapHeaderSize  = 16
)

type snapTenant struct {
	name  string
	limit uint64
	conns []string
}

type snapshot struct {
	shardID int
	tenants []snapTenant
}

// encodeSnapshot serializes a snapshot:
//
//	header: magic u32 | version u16 | shard u16 | tenantCount u32 | crc u32
//	body:   repeat( limit u64 | nameLen u32 | name | connCount u32 |
//	                repeat( connLen u32 | connID ) )
//
// crc covers the body only.
func encodeSnapshot(s snapshot) []byte {
	var body []byte
	for _, t := range s.tenants {
		body = binary.LittleEndian.AppendUint64(body, t.limit)
		body = binary.LittleEndian.AppendUint32(body, uint32(len(t.name)))
		body = append(body, t.name...)
		body = binary.LittleEndian.AppendUint32(body, uint32(len(t.conns)))
		for _, c := range t.conns {
			body = binary.LittleEndian.AppendUint32(body, uint32(len(c)))
			body = append(body, c...)
		}
	}

	out := make([]byte, snapHeaderSize, snapHeaderSize+len(body))
	binary.LittleEndian.PutUint32(out[0:4], snapshotMagic)
	binary.LittleEndian.PutUint16(out[4:6], snapshotVersion)
	binary.LittleEndian.PutUint16(out[6:8], uint16(s.shardID))
	binary.LittleEndian.PutUint32(out[8:12], uint32(len(s.tenants)))
	binary.LittleEndian.PutUint32(out[12:16], crc32.ChecksumIEEE(body))
	return append(out, body...)
}

func decodeSnapshot(raw []byte) (snapshot, error) {
	if len(raw) < snapHeaderSize {
		return snapshot{}, errTruncatedFrame
	}
	if binary.LittleEndian.Uint32(raw[0:4]) != snapshotMagic {
		return snapshot{}, errBadMagic
	}
	if binary.LittleEndian.Uint16(raw[4:6]) != snapshotVersion {
		return snapshot{}, errors.New("connledger: unsupported snapshot version")
	}
	shardID := int(binary.LittleEndian.Uint16(raw[6:8]))
	count := int(binary.LittleEndian.Uint32(raw[8:12]))
	body := raw[snapHeaderSize:]
	if crc32.ChecksumIEEE(body) != binary.LittleEndian.Uint32(raw[12:16]) {
		return snapshot{}, errBadCRC
	}

	s := snapshot{shardID: shardID, tenants: make([]snapTenant, 0, count)}
	p := body
	for i := 0; i < count; i++ {
		var t snapTenant
		var err error
		if len(p) < 12 {
			return snapshot{}, errTruncatedFrame
		}
		t.limit = binary.LittleEndian.Uint64(p[:8])
		nameLen := int(binary.LittleEndian.Uint32(p[8:12]))
		p = p[12:]
		if nameLen > len(p) {
			return snapshot{}, errTruncatedFrame
		}
		t.name = string(p[:nameLen])
		p = p[nameLen:]
		if len(p) < 4 {
			return snapshot{}, errTruncatedFrame
		}
		connCount := int(binary.LittleEndian.Uint32(p[:4]))
		p = p[4:]
		t.conns = make([]string, 0, connCount)
		for j := 0; j < connCount; j++ {
			var c string
			c, p, err = takeLenString(p)
			if err != nil {
				return snapshot{}, err
			}
			t.conns = append(t.conns, c)
		}
		s.tenants = append(s.tenants, t)
	}
	return s, nil
}

// takeLenString reads a u32-length-prefixed string from p.
func takeLenString(p []byte) (string, []byte, error) {
	if len(p) < 4 {
		return "", nil, errTruncatedFrame
	}
	n := int(binary.LittleEndian.Uint32(p[:4]))
	p = p[4:]
	if n < 0 || n > len(p) {
		return "", nil, errTruncatedFrame
	}
	return string(p[:n]), p[n:], nil
}

// captureLocked snapshots in-memory state. Caller holds s.mu.
func (s *shard) captureLocked() snapshot {
	snap := snapshot{shardID: s.id, tenants: make([]snapTenant, 0, len(s.tenants))}
	names := make([]string, 0, len(s.tenants))
	for name := range s.tenants {
		names = append(names, name)
	}
	sort.Strings(names)
	for _, name := range names {
		t := s.tenants[name]
		conns := make([]string, 0, len(t.conns))
		for c := range t.conns {
			conns = append(conns, c)
		}
		sort.Strings(conns)
		snap.tenants = append(snap.tenants, snapTenant{
			name:  name,
			limit: t.limit,
			conns: conns,
		})
	}
	return snap
}

// runCompaction performs the two-phase safe rewrite:
//
//  1. Under lock: capture state and rotate to a fresh barrier segment, so all
//     subsequent appends land in a segment not covered by the snapshot.
//  2. Without lock: write the snapshot atomically (temp + fsync + rename +
//     dir fsync). Mutations continue against the barrier segment meanwhile.
//  3. Under lock: delete every segment at or before the barrier and recompute
//     live WAL size.
//
// Replay is idempotent, so a crash in any phase still yields identical state.
func (s *shard) runCompaction() {
	defer s.compactWg.Done()

	s.mu.Lock()
	snap := s.captureLocked()
	barrierSeq := s.segSeq
	if err := s.rotateLocked(); err != nil {
		s.compacting = false
		s.mu.Unlock()
		return
	}
	s.mu.Unlock()

	data := encodeSnapshot(snap)
	if err := atomicWriteFile(s.snapshotPath(), data); err != nil {
		s.mu.Lock()
		s.compacting = false
		s.mu.Unlock()
		return
	}

	s.mu.Lock()
	defer s.mu.Unlock()

	seqs, _ := listSegmentSeqs(s.dir, s.id)
	for _, seq := range seqs {
		if seq > barrierSeq {
			continue
		}
		_ = os.Remove(s.segmentPath(seq))
	}
	_ = syncDir(s.dir)

	remaining, _ := listSegmentSeqs(s.dir, s.id)
	var total int64
	for _, seq := range remaining {
		if info, err := os.Stat(s.segmentPath(seq)); err == nil {
			total += info.Size()
		}
	}
	s.walBytes = total
	s.stats.compactions.Add(1)
	s.compacting = false
}
