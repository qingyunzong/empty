package prefixrt

import (
	"encoding/binary"
	"errors"
	"hash/crc32"
	"io"
	"os"
	"path/filepath"
)

var (
	snapMagic   = [4]byte{'P', 'R', 'T', '1'}
	snapVersion = byte(1)
)

type snapshotData struct {
	generation uint64
	routes     []*Route
}

// writeSnapshot persists routes to a new file, fsyncs it, then atomically
// promotes it over snapshot.idx while retaining the previous file as
// snapshot.prev. A crash at any point leaves at least one fully valid index.
//
// Layout: magic(4) | version(1) | generation(8) | count(8) | records... | crc(4)
// The trailing crc covers every preceding byte, so any torn or corrupted byte
// is detected and the previous backup is used instead.
func writeSnapshot(dir string, gen uint64, routes []*Route) error {
	tmp := filepath.Join(dir, snapName+tmpSuffix)
	f, err := os.OpenFile(tmp, os.O_RDWR|os.O_CREATE|os.O_TRUNC, 0o600)
	if err != nil {
		return err
	}
	committed := false
	defer func() {
		if !committed {
			f.Close()
			os.Remove(tmp)
		}
	}()

	hasher := crc32.New(crcTable)
	bw := bufioNewWriter(io.MultiWriter(f, hasher))

	hdr := make([]byte, 21)
	copy(hdr[0:4], snapMagic[:])
	hdr[4] = snapVersion
	putU64(hdr[5:], gen)
	putU64(hdr[13:], uint64(len(routes)))
	if _, err := bw.Write(hdr); err != nil {
		return err
	}
	for _, r := range routes {
		if err := writeRecord(bw, recUpsert, encodeRoute(r)); err != nil {
			return err
		}
	}
	if err := bw.Flush(); err != nil {
		return err
	}
	var sum [4]byte
	putU32(sum[:], hasher.Sum32())
	if _, err := f.Write(sum[:]); err != nil {
		return err
	}
	if err := f.Sync(); err != nil {
		return err
	}
	if err := f.Close(); err != nil {
		return err
	}

	main := filepath.Join(dir, snapName)
	backup := filepath.Join(dir, backupName)
	if _, err := os.Stat(main); err == nil {
		if err := os.Rename(main, backup); err != nil {
			return err
		}
	}
	if err := os.Rename(tmp, main); err != nil {
		return err
	}
	if err := syncDir(dir); err != nil {
		return err
	}
	committed = true
	return nil
}

// readSnapshot loads the newest valid snapshot, falling back to snapshot.prev
// when snapshot.idx is missing or corrupt.
func readSnapshot(dir string) (*snapshotData, error) {
	for _, name := range []string{snapName, backupName} {
		data, err := readOneSnapshot(filepath.Join(dir, name))
		switch {
		case err == nil:
			return data, nil
		case errors.Is(err, os.ErrNotExist):
			continue
		default:
			// Any corruption (bad magic, checksum mismatch, torn write) means
			// this index is unusable; try the backup, then fall back to a
			// cold start replayed from the WAL.
			continue
		}
	}
	return nil, nil
}

func readOneSnapshot(path string) (*snapshotData, error) {
	f, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	defer f.Close()

	info, err := f.Stat()
	if err != nil {
		return nil, err
	}
	if info.Size() < 25 {
		return nil, errCorrupt
	}

	expectedSum := make([]byte, 4)
	if _, err := f.ReadAt(expectedSum, info.Size()-4); err != nil {
		return nil, err
	}
	if _, err := f.Seek(0, io.SeekStart); err != nil {
		return nil, err
	}

	hr := newHashingReader(io.LimitReader(f, info.Size()-4))
	hdr := make([]byte, 21)
	if _, err := io.ReadFull(hr, hdr); err != nil {
		return nil, errCorrupt
	}
	var magic [4]byte
	copy(magic[:], hdr[0:4])
	if magic != snapMagic || hdr[4] != snapVersion {
		return nil, errCorrupt
	}
	gen := binary.BigEndian.Uint64(hdr[5:])
	count := binary.BigEndian.Uint64(hdr[13:])
	if count > maxSnapshotRoutes {
		return nil, errCorrupt
	}

	data := &snapshotData{generation: gen, routes: make([]*Route, 0, count)}
	for i := uint64(0); i < count; i++ {
		recType, payload, _, rerr := readRecordBytes(hr)
		if rerr != nil || recType != recUpsert {
			return nil, errCorrupt
		}
		route, rest, derr := decodeRoute(payload)
		if derr != nil || len(rest) != 0 {
			return nil, errCorrupt
		}
		data.routes = append(data.routes, route)
	}
	if hr.h.Sum32() != binary.BigEndian.Uint32(expectedSum) {
		return nil, errCorrupt
	}
	return data, nil
}

func syncDir(dir string) error {
	d, err := os.Open(dir)
	if err != nil {
		return err
	}
	defer d.Close()
	return d.Sync()
}
