package intervalstats

import (
	"bufio"
	"encoding/binary"
	"hash/crc32"
	"io"
	"os"
	"path/filepath"
)

const (
	snapMagic     = "ISTATSNP"
	snapshotName  = "snapshot.bin"
	snapshotTmp   = "snapshot.bin.tmp"
	snapHeaderLen = 8 + 8 + 8 + 8 // magic, version, prunedBelow, numEntries
)

// writeSnapshotLocked serializes the in-memory state to a temporary file,
// fsyncs it and atomically renames it over snapshot.bin. A trailing CRC32C
// covers everything after the magic, so a torn snapshot is detected on
// load. Callers must hold the store lock.
func (s *Store) writeSnapshotLocked() error {
	tmpPath := filepath.Join(s.dir, snapshotTmp)
	f, err := os.OpenFile(tmpPath, os.O_CREATE|os.O_WRONLY|os.O_TRUNC, 0o666)
	if err != nil {
		return err
	}
	bw := bufio.NewWriterSize(f, 1<<16)
	h := crc32.New(castagnoli)
	if _, err := bw.WriteString(snapMagic); err != nil {
		f.Close()
		return err
	}
	w := io.MultiWriter(bw, h)
	var hdr [24]byte
	binary.LittleEndian.PutUint64(hdr[0:8], s.version)
	binary.LittleEndian.PutUint64(hdr[8:16], s.prunedBelow)
	binary.LittleEndian.PutUint64(hdr[16:24], uint64(s.ix.n))
	if _, err := w.Write(hdr[:]); err != nil {
		f.Close()
		return err
	}
	var rec [20]byte
	for _, b := range s.ix.buckets {
		for _, e := range b {
			binary.LittleEndian.PutUint16(rec[0:2], uint16(len(e.key)))
			binary.LittleEndian.PutUint32(rec[2:6], uint32(len(e.hist)))
			if _, err := w.Write(rec[0:6]); err != nil {
				f.Close()
				return err
			}
			if _, err := w.Write([]byte(e.key)); err != nil {
				f.Close()
				return err
			}
			for _, vv := range e.hist {
				binary.LittleEndian.PutUint64(rec[0:8], vv.version)
				binary.LittleEndian.PutUint64(rec[8:16], uint64(vv.value))
				if _, err := w.Write(rec[0:16]); err != nil {
					f.Close()
					return err
				}
			}
		}
	}
	if err := bw.Flush(); err != nil {
		f.Close()
		return err
	}
	var sum [4]byte
	binary.LittleEndian.PutUint32(sum[:], h.Sum32())
	if _, err := f.Write(sum[:]); err != nil {
		f.Close()
		return err
	}
	if err := f.Sync(); err != nil {
		f.Close()
		return err
	}
	if err := f.Close(); err != nil {
		return err
	}
	if err := os.Rename(tmpPath, filepath.Join(s.dir, snapshotName)); err != nil {
		return err
	}
	syncDir(s.dir)
	return nil
}

// loadSnapshot reads and verifies snapshot.bin. Any integrity failure
// returns ErrCorrupt (wrapped).
func loadSnapshot(path string) (ix orderedIndex, version, prunedBelow uint64, err error) {
	data, err := os.ReadFile(path)
	if err != nil {
		return ix, 0, 0, err
	}
	if len(data) < snapHeaderLen+4 || string(data[:8]) != snapMagic {
		return ix, 0, 0, ErrCorrupt
	}
	body, sumBytes := data[8:len(data)-4], data[len(data)-4:]
	if crc32.Checksum(body, castagnoli) != binary.LittleEndian.Uint32(sumBytes) {
		return ix, 0, 0, ErrCorrupt
	}
	version = binary.LittleEndian.Uint64(body[0:8])
	prunedBelow = binary.LittleEndian.Uint64(body[8:16])
	n := binary.LittleEndian.Uint64(body[16:24])
	pos := 24
	need := func(k int) error {
		if pos+k > len(body) {
			return ErrCorrupt
		}
		return nil
	}
	var prevKey string
	for i := uint64(0); i < n; i++ {
		if err := need(6); err != nil {
			return ix, 0, 0, err
		}
		klen := int(binary.LittleEndian.Uint16(body[pos : pos+2]))
		hlen := int(binary.LittleEndian.Uint32(body[pos+2 : pos+6]))
		pos += 6
		if err := need(klen); err != nil {
			return ix, 0, 0, err
		}
		key := string(body[pos : pos+klen])
		pos += klen
		if i > 0 && key <= prevKey {
			return ix, 0, 0, ErrCorrupt
		}
		prevKey = key
		if hlen < 1 || hlen > len(body) {
			return ix, 0, 0, ErrCorrupt
		}
		e := &keyEntry{key: key, hist: make([]versionedValue, hlen)}
		var prevVer uint64
		for j := 0; j < hlen; j++ {
			if err := need(16); err != nil {
				return ix, 0, 0, err
			}
			v := binary.LittleEndian.Uint64(body[pos : pos+8])
			val := int64(binary.LittleEndian.Uint64(body[pos+8 : pos+16]))
			pos += 16
			if j > 0 && v <= prevVer {
				return ix, 0, 0, ErrCorrupt
			}
			prevVer = v
			e.hist[j] = versionedValue{version: v, value: val}
		}
		ix.getOrInsert(key).hist = e.hist
	}
	if pos != len(body) {
		return ix, 0, 0, ErrCorrupt
	}
	return ix, version, prunedBelow, nil
}

func syncDir(dir string) {
	d, err := os.Open(dir)
	if err != nil {
		return
	}
	d.Sync()
	d.Close()
}
