package delayidx

import (
	"bufio"
	"encoding/binary"
	"fmt"
	"hash/crc32"
	"io"
	"os"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
)

const (
	manifestName   = "CURRENT"
	snapshotPrefix = "snapshot-"
	walPrefix      = "wal-"
	fileSuffix     = ".pdx"
)

type manifest struct {
	gen         uint64
	snapshotLSN uint64
	walBase     uint64
}

func snapshotPath(dir string, gen uint64) string {
	return filepath.Join(dir, fmt.Sprintf("%s%016x%s", snapshotPrefix, gen, fileSuffix))
}

func walPath(dir string, gen uint64) string {
	return filepath.Join(dir, fmt.Sprintf("%s%016x%s", walPrefix, gen, fileSuffix))
}

func writeManifest(dir string, m manifest) error {
	var b [44]byte
	copy(b[0:8], manifestMagic[:])
	binary.LittleEndian.PutUint32(b[8:12], 1)
	binary.LittleEndian.PutUint64(b[12:20], m.gen)
	binary.LittleEndian.PutUint64(b[20:28], m.snapshotLSN)
	binary.LittleEndian.PutUint64(b[28:36], m.walBase)
	binary.LittleEndian.PutUint32(b[36:40], crc32.Checksum(b[0:36], crcTable))

	tmp := filepath.Join(dir, manifestName+".tmp")
	f, err := os.OpenFile(tmp, os.O_RDWR|os.O_CREATE|os.O_TRUNC, 0o600)
	if err != nil {
		return err
	}
	if _, err = f.Write(b[:]); err == nil {
		err = f.Sync()
	}
	if closeErr := f.Close(); err == nil {
		err = closeErr
	}
	if err != nil {
		os.Remove(tmp)
		return err
	}
	if err := os.Rename(tmp, filepath.Join(dir, manifestName)); err != nil {
		os.Remove(tmp)
		return err
	}
	return syncDir(dir)
}

func readManifest(dir string) (manifest, error) {
	data, err := os.ReadFile(filepath.Join(dir, manifestName))
	if err != nil {
		return manifest{}, err
	}
	if len(data) != 44 || string(data[0:8]) != string(manifestMagic[:]) {
		return manifest{}, ErrCorrupt
	}
	if binary.LittleEndian.Uint32(data[8:12]) != 1 {
		return manifest{}, ErrCorrupt
	}
	if crc32.Checksum(data[0:36], crcTable) != binary.LittleEndian.Uint32(data[36:40]) {
		return manifest{}, ErrCorrupt
	}
	return manifest{
		gen:         binary.LittleEndian.Uint64(data[12:20]),
		snapshotLSN: binary.LittleEndian.Uint64(data[20:28]),
		walBase:     binary.LittleEndian.Uint64(data[28:36]),
	}, nil
}

type snapEntry struct {
	rev     uint64
	due     int64
	id      string
	payload []byte
}

func writeSnapshot(dir string, gen, lastLSN uint64, tickNanos int64, entries []snapEntry) (int64, error) {
	sort.Slice(entries, func(i, j int) bool { return entries[i].id < entries[j].id })
	tmp, err := os.CreateTemp(dir, snapshotPrefix+"*.tmp")
	if err != nil {
		return 0, err
	}
	tmpName := tmp.Name()
	ok := false
	defer func() {
		if !ok {
			tmp.Close()
			os.Remove(tmpName)
		}
	}()

	bw := bufio.NewWriterSize(tmp, 512*1024)
	h := crc32.New(crcTable)
	mw := io.MultiWriter(bw, h)

	var hdr [snapshotHeaderSize]byte
	copy(hdr[0:8], snapshotMagic[:])
	binary.LittleEndian.PutUint32(hdr[8:12], snapshotVersion)
	binary.LittleEndian.PutUint64(hdr[16:24], lastLSN)
	binary.LittleEndian.PutUint64(hdr[24:32], gen)
	binary.LittleEndian.PutUint64(hdr[32:40], uint64(len(entries)))
	binary.LittleEndian.PutUint64(hdr[40:48], uint64(tickNanos))
	if _, err := mw.Write(hdr[:]); err != nil {
		return 0, err
	}

	var eh [32]byte
	for _, e := range entries {
		binary.LittleEndian.PutUint64(eh[0:8], e.rev)
		binary.LittleEndian.PutUint64(eh[8:16], uint64(e.due))
		binary.LittleEndian.PutUint32(eh[16:20], uint32(len(e.id)))
		binary.LittleEndian.PutUint32(eh[20:24], uint32(len(e.payload)))
		binary.LittleEndian.PutUint32(eh[24:28], 0)
		binary.LittleEndian.PutUint32(eh[28:32], 0)
		if _, err := mw.Write(eh[:]); err != nil {
			return 0, err
		}
		if _, err := mw.Write([]byte(e.id)); err != nil {
			return 0, err
		}
		if len(e.payload) > 0 {
			if _, err := mw.Write(e.payload); err != nil {
				return 0, err
			}
		}
	}

	if err := bw.Flush(); err != nil {
		return 0, err
	}
	var footer [4]byte
	binary.LittleEndian.PutUint32(footer[:], h.Sum32())
	if _, err := tmp.Write(footer[:]); err != nil {
		return 0, err
	}
	if err := tmp.Sync(); err != nil {
		return 0, err
	}
	if err := tmp.Close(); err != nil {
		return 0, err
	}
	final := snapshotPath(dir, gen)
	if err := os.Rename(tmpName, final); err != nil {
		return 0, err
	}
	if err := syncDir(dir); err != nil {
		return 0, err
	}
	ok = true
	st, err := os.Stat(final)
	if err != nil {
		return 0, err
	}
	return st.Size(), nil
}

func loadSnapshot(path string, wantGen uint64) (map[string]*entry, uint64, int64, error) {
	data, err := os.ReadFile(path)
	if err != nil {
		return nil, 0, 0, err
	}
	if len(data) < snapshotHeaderSize+4 || string(data[0:8]) != string(snapshotMagic[:]) {
		return nil, 0, 0, ErrCorrupt
	}
	if binary.LittleEndian.Uint32(data[8:12]) != snapshotVersion {
		return nil, 0, 0, ErrCorrupt
	}
	body := data[:len(data)-4]
	if crc32.Checksum(body, crcTable) != binary.LittleEndian.Uint32(data[len(data)-4:]) {
		return nil, 0, 0, ErrCorrupt
	}
	lastLSN := binary.LittleEndian.Uint64(data[16:24])
	gen := binary.LittleEndian.Uint64(data[24:32])
	if gen != wantGen {
		return nil, 0, 0, ErrCorrupt
	}
	tickNanos := int64(binary.LittleEndian.Uint64(data[40:48]))
	count := binary.LittleEndian.Uint64(data[32:40])
	if count > uint64(len(body)/32) {
		return nil, 0, 0, ErrCorrupt
	}
	out := make(map[string]*entry, int(count))
	off := snapshotHeaderSize
	for i := uint64(0); i < count; i++ {
		if off+32 > len(body) {
			return nil, 0, 0, ErrCorrupt
		}
		rev := binary.LittleEndian.Uint64(body[off : off+8])
		dueNanos := int64(binary.LittleEndian.Uint64(body[off+8 : off+16]))
		keyLen := int(binary.LittleEndian.Uint32(body[off+16 : off+20]))
		payloadLen := int(binary.LittleEndian.Uint32(body[off+20 : off+24]))
		off += 32
		if keyLen <= 0 || off+keyLen+payloadLen > len(body) {
			return nil, 0, 0, ErrCorrupt
		}
		id := string(body[off : off+keyLen])
		off += keyLen
		var payload []byte
		if payloadLen > 0 {
			payload = append([]byte(nil), body[off:off+payloadLen]...)
		}
		off += payloadLen
		if _, exists := out[id]; exists {
			return nil, 0, 0, ErrCorrupt
		}
		tick := tickNanos
		if tick <= 0 {
			tick = 1
		}
		out[id] = &entry{
			id: id, due: floorTick(dueNanos, tick), dueNanos: dueNanos,
			rev: rev, payload: payload, level: -1, slot: -1,
		}
	}
	if off != len(body) {
		return nil, 0, 0, ErrCorrupt
	}
	return out, lastLSN, tickNanos, nil
}

func syncDir(dir string) error {
	f, err := os.Open(dir)
	if err != nil {
		return err
	}
	err = f.Sync()
	if closeErr := f.Close(); err == nil {
		err = closeErr
	}
	return err
}

func listGenerations(dir string) []uint64 {
	ents, err := os.ReadDir(dir)
	if err != nil {
		return nil
	}
	seen := make(map[uint64]struct{})
	for _, de := range ents {
		name := de.Name()
		var rest string
		switch {
		case strings.HasPrefix(name, snapshotPrefix):
			rest = strings.TrimPrefix(name, snapshotPrefix)
		case strings.HasPrefix(name, walPrefix):
			rest = strings.TrimPrefix(name, walPrefix)
		default:
			continue
		}
		hex := strings.TrimSuffix(rest, fileSuffix)
		if hex == rest || len(hex) != 16 {
			continue
		}
		g, err := strconv.ParseUint(hex, 16, 64)
		if err != nil {
			continue
		}
		seen[g] = struct{}{}
	}
	out := make([]uint64, 0, len(seen))
	for g := range seen {
		out = append(out, g)
	}
	sort.Slice(out, func(i, j int) bool { return out[i] > out[j] })
	return out
}

func cleanupGenerations(dir string, gen uint64) {
	for _, g := range listGenerations(dir) {
		if g+1 >= gen {
			continue
		}
		os.Remove(snapshotPath(dir, g))
		os.Remove(walPath(dir, g))
	}
}

func cleanupTempFiles(dir string) {
	ents, err := os.ReadDir(dir)
	if err != nil {
		return
	}
	for _, de := range ents {
		name := de.Name()
		if strings.HasSuffix(name, ".tmp") &&
			(strings.HasPrefix(name, snapshotPrefix) || name == manifestName+".tmp") {
			os.Remove(filepath.Join(dir, name))
		}
	}
}
