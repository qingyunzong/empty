package expiryguard

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"errors"
	"fmt"
	"hash/crc32"
	"io"
	"math"
	"os"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
	"sync"

	"prescreen.local/ps-28ebbc6b6b/cleanuplog"
	"prescreen.local/ps-28ebbc6b6b/sweep"
)

const maxVersionPayload = 32 << 20

// VersionRecord is the durable physical representation of one key version.
type VersionRecord struct {
	Key               string
	Version           uint64
	Logical           uint64
	CreatedAtUnixNano int64
	ExpiresAtUnixNano int64
	Value             []byte
	Digest            string
}

// StoredVersion is a scanned version record with its layer and frame location.
type StoredVersion struct {
	Layer     string
	Record    VersionRecord
	Offset    int64
	FrameSize int
}

// SegmentStore manages immutable hierarchy segment files and one active append
// segment. Reclaim rewrites affected segments atomically and idempotently.
type SegmentStore struct {
	dir           string
	opts          Options
	mu            sync.Mutex
	layers        []sweep.Layer
	activeID      string
	active        *os.File
	activeRecords int
	activeBytes   int64
	nextLayerSeq  uint64
}

func openSegmentStore(dir string, opts Options) (*SegmentStore, error) {
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return nil, err
	}

	store := &SegmentStore{dir: dir, opts: opts}
	entries, err := os.ReadDir(dir)
	if err != nil {
		return nil, err
	}

	var paths []string
	for _, entry := range entries {
		if !entry.IsDir() && filepath.Ext(entry.Name()) == ".seg" {
			paths = append(paths, filepath.Join(dir, entry.Name()))
		}
	}
	sort.Strings(paths)

	for _, path := range paths {
		stored, layer, validEnd, err := scanSegment(path)
		if err != nil {
			return nil, err
		}
		info, err := os.Stat(path)
		if err != nil {
			return nil, err
		}
		if info.Size() > validEnd {
			repair, err := os.OpenFile(path, os.O_RDWR, 0o644)
			if err != nil {
				return nil, err
			}
			if err := repair.Truncate(validEnd); err != nil {
				_ = repair.Close()
				return nil, err
			}
			if err := repair.Sync(); err != nil {
				_ = repair.Close()
				return nil, err
			}
			if err := repair.Close(); err != nil {
				return nil, err
			}
			layer.Size = validEnd
			layer.RecordCount = len(stored)
		}
		store.layers = append(store.layers, layer)
		if seq := parseLayerSeq(layer.ID); seq > store.nextLayerSeq {
			store.nextLayerSeq = seq
		}
	}

	if len(store.layers) == 0 {
		store.nextLayerSeq = 1
		id := layerID(1)
		path := filepath.Join(dir, id+".seg")
		file, err := os.OpenFile(path, os.O_RDWR|os.O_CREATE|os.O_APPEND, 0o644)
		if err != nil {
			return nil, err
		}
		store.active = file
		store.activeID = id
		store.layers = append(store.layers, sweep.Layer{ID: id, Path: id + ".seg"})
		if err := sweep.SyncDir(dir); err != nil {
			_ = file.Close()
			return nil, err
		}
		return store, nil
	}

	active := store.layers[len(store.layers)-1]
	file, err := os.OpenFile(filepath.Join(dir, active.Path), os.O_RDWR|os.O_APPEND, 0o644)
	if err != nil {
		return nil, err
	}
	store.active = file
	store.activeID = active.ID
	store.activeRecords = active.RecordCount
	store.activeBytes = active.Size
	return store, nil
}

func (s *SegmentStore) Append(record VersionRecord) (StoredVersion, string, error) {
	s.mu.Lock()
	defer s.mu.Unlock()

	frame, err := encodeVersionFrame(record)
	if err != nil {
		return StoredVersion{}, "", err
	}
	layerID := s.activeID
	offset := s.activeBytes
	if err := writeAllFile(s.active, frame); err != nil {
		return StoredVersion{}, layerID, err
	}
	if !s.opts.DisableWriteSync {
		if err := s.active.Sync(); err != nil {
			return StoredVersion{}, layerID, err
		}
	}

	s.activeRecords++
	s.activeBytes += int64(len(frame))
	s.updateActiveLayerLocked()

	if s.shouldRotateLocked() {
		if err := s.rotateLocked(); err != nil {
			return StoredVersion{}, layerID, err
		}
	}

	return StoredVersion{
		Layer:     layerID,
		Record:    record,
		Offset:    offset,
		FrameSize: len(frame),
	}, layerID, nil
}

func (s *SegmentStore) shouldRotateLocked() bool {
	return (s.opts.MaxSegmentRecords > 0 && s.activeRecords >= s.opts.MaxSegmentRecords) ||
		(s.opts.MaxSegmentBytes > 0 && s.activeBytes >= s.opts.MaxSegmentBytes)
}

func (s *SegmentStore) updateActiveLayerLocked() {
	for i := range s.layers {
		if s.layers[i].ID == s.activeID {
			s.layers[i].RecordCount = s.activeRecords
			s.layers[i].Size = s.activeBytes
			return
		}
	}
}

func (s *SegmentStore) rotateLocked() error {
	if err := s.active.Sync(); err != nil {
		return err
	}
	if err := s.active.Close(); err != nil {
		return err
	}
	s.active = nil

	s.nextLayerSeq++
	id := layerID(s.nextLayerSeq)
	path := filepath.Join(s.dir, id+".seg")
	file, err := os.OpenFile(path, os.O_RDWR|os.O_CREATE|os.O_APPEND, 0o644)
	if err != nil {
		return err
	}
	if err := sweep.SyncDir(s.dir); err != nil {
		_ = file.Close()
		return err
	}

	s.active = file
	s.activeID = id
	s.activeRecords = 0
	s.activeBytes = 0
	s.layers = append(s.layers, sweep.Layer{ID: id, Path: id + ".seg"})
	return nil
}

func (s *SegmentStore) Layers() []sweep.Layer {
	s.mu.Lock()
	defer s.mu.Unlock()
	return append([]sweep.Layer(nil), s.layers...)
}

func (s *SegmentStore) ScanAll() ([]StoredVersion, error) {
	s.mu.Lock()
	defer s.mu.Unlock()

	var all []StoredVersion
	for _, layer := range s.layers {
		stored, _, _, err := scanSegment(filepath.Join(s.dir, layer.Path))
		if err != nil {
			return nil, err
		}
		for _, version := range stored {
			version.Layer = layer.ID
			all = append(all, version)
		}
	}
	return all, nil
}

// ReclaimItems implements sweep.Reclaimer.
func (s *SegmentStore) ReclaimItems(ctx context.Context, items []cleanuplog.Item) (map[string]sweep.Layer, error) {
	s.mu.Lock()
	defer s.mu.Unlock()

	removed := make(map[string]map[uint64]struct{})
	for _, item := range items {
		if removed[item.Key] == nil {
			removed[item.Key] = map[uint64]struct{}{}
		}
		removed[item.Key][item.Version] = struct{}{}
	}

	updated := make(map[string]sweep.Layer)
	for i := range s.layers {
		if err := ctx.Err(); err != nil {
			return nil, err
		}
		layer := s.layers[i]
		newLayer, changed, err := s.rewriteLayerLocked(layer, removed)
		if err != nil {
			return nil, err
		}
		if changed {
			s.layers[i] = newLayer
			updated[newLayer.ID] = newLayer
		}
	}
	return updated, nil
}

func (s *SegmentStore) rewriteLayerLocked(layer sweep.Layer, removed map[string]map[uint64]struct{}) (sweep.Layer, bool, error) {
	path := filepath.Join(s.dir, layer.Path)
	stored, scannedLayer, _, err := scanSegment(path)
	if err != nil {
		return sweep.Layer{}, false, err
	}

	tmp, err := os.CreateTemp(s.dir, ".reclaim-*.tmp")
	if err != nil {
		return sweep.Layer{}, false, err
	}
	tmpName := tmp.Name()
	committed := false
	defer func() {
		if !committed {
			_ = os.Remove(tmpName)
		}
	}()

	hasher := sha256.New()
	writer := io.MultiWriter(tmp, hasher)
	removedCount := 0
	var writtenBytes int64

	for _, version := range stored {
		if versions, ok := removed[version.Record.Key]; ok {
			if _, isRemoved := versions[version.Record.Version]; isRemoved {
				removedCount++
				continue
			}
		}
		frame, err := encodeVersionFrame(version.Record)
		if err != nil {
			_ = tmp.Close()
			return sweep.Layer{}, false, err
		}
		if _, err := writer.Write(frame); err != nil {
			_ = tmp.Close()
			return sweep.Layer{}, false, err
		}
		writtenBytes += int64(len(frame))
	}

	if err := tmp.Sync(); err != nil {
		_ = tmp.Close()
		return sweep.Layer{}, false, err
	}
	if err := tmp.Chmod(0o644); err != nil {
		_ = tmp.Close()
		return sweep.Layer{}, false, err
	}
	if err := tmp.Close(); err != nil {
		return sweep.Layer{}, false, err
	}

	if removedCount == 0 {
		return layer, false, nil
	}

	activeRewritten := layer.ID == s.activeID
	if activeRewritten && s.active != nil {
		if err := s.active.Close(); err != nil {
			return sweep.Layer{}, false, err
		}
		s.active = nil
	}

	if err := os.Rename(tmpName, path); err != nil {
		if activeRewritten {
			_ = s.reopenActiveLocked(layer.Path)
		}
		return sweep.Layer{}, false, err
	}
	committed = true
	if err := sweep.SyncDir(s.dir); err != nil {
		return sweep.Layer{}, true, err
	}

	newLayer := sweep.Layer{
		ID:          layer.ID,
		Path:        layer.Path,
		RecordCount: scannedLayer.RecordCount - removedCount,
		Size:        writtenBytes,
		Checksum:    "sha256:" + hex.EncodeToString(hasher.Sum(nil)),
	}
	if activeRewritten {
		if err := s.reopenActiveLocked(layer.Path); err != nil {
			return newLayer, true, err
		}
		s.activeRecords = newLayer.RecordCount
		s.activeBytes = newLayer.Size
	}
	return newLayer, true, nil
}

func (s *SegmentStore) reopenActiveLocked(path string) error {
	file, err := os.OpenFile(filepath.Join(s.dir, path), os.O_RDWR|os.O_APPEND, 0o644)
	if err != nil {
		return err
	}
	s.active = file
	return nil
}

func (s *SegmentStore) Close() error {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.active == nil {
		return nil
	}
	if err := s.active.Sync(); err != nil {
		_ = s.active.Close()
		s.active = nil
		return err
	}
	if err := s.active.Close(); err != nil {
		s.active = nil
		return err
	}
	s.active = nil
	return nil
}

func scanSegment(path string) ([]StoredVersion, sweep.Layer, int64, error) {
	file, err := os.Open(path)
	if err != nil {
		return nil, sweep.Layer{}, 0, err
	}
	defer file.Close()

	layer := sweep.Layer{
		ID:   strings.TrimSuffix(filepath.Base(path), filepath.Ext(path)),
		Path: filepath.Base(path),
	}
	var stored []StoredVersion
	var validEnd int64

	for {
		var header [8]byte
		n, err := io.ReadFull(file, header[:])
		if errors.Is(err, io.EOF) && n == 0 {
			break
		}
		if err != nil {
			break
		}

		payloadLength := binary.BigEndian.Uint32(header[0:4])
		expectedCRC := binary.BigEndian.Uint32(header[4:8])
		if payloadLength == 0 || payloadLength > maxVersionPayload {
			return nil, layer, validEnd, fmt.Errorf("expiryguard: invalid segment payload length %d at offset %d", payloadLength, validEnd)
		}

		payload := make([]byte, payloadLength)
		if _, err := io.ReadFull(file, payload); err != nil {
			break
		}
		if crc32.ChecksumIEEE(payload) != expectedCRC {
			break
		}

		record, err := decodeVersionPayload(payload)
		if err != nil {
			return nil, layer, validEnd, err
		}
		stored = append(stored, StoredVersion{
			Record:    record,
			Offset:    validEnd,
			FrameSize: 8 + int(payloadLength),
		})
		validEnd += int64(8 + payloadLength)
	}

	layer.RecordCount = len(stored)
	layer.Size = validEnd
	return stored, layer, validEnd, nil
}

func encodeVersionFrame(record VersionRecord) ([]byte, error) {
	if len(record.Key) > math.MaxUint16 {
		return nil, errors.New("expiryguard: key too long")
	}
	if len(record.Value) > math.MaxUint32 {
		return nil, errors.New("expiryguard: value too long")
	}
	if len(record.Digest) > math.MaxUint16 {
		return nil, errors.New("expiryguard: digest too long")
	}

	payload := make([]byte, 0, 64+len(record.Key)+len(record.Value)+len(record.Digest))
	payload = binary.BigEndian.AppendUint16(payload, uint16(len(record.Key)))
	payload = append(payload, record.Key...)
	payload = binary.BigEndian.AppendUint64(payload, record.Version)
	payload = binary.BigEndian.AppendUint64(payload, record.Logical)
	payload = binary.BigEndian.AppendUint64(payload, uint64(record.CreatedAtUnixNano))
	payload = binary.BigEndian.AppendUint64(payload, uint64(record.ExpiresAtUnixNano))
	payload = binary.BigEndian.AppendUint32(payload, uint32(len(record.Value)))
	payload = append(payload, record.Value...)
	payload = binary.BigEndian.AppendUint16(payload, uint16(len(record.Digest)))
	payload = append(payload, record.Digest...)

	if len(payload) > maxVersionPayload {
		return nil, fmt.Errorf("expiryguard: version payload %d exceeds limit", len(payload))
	}
	frame := make([]byte, 8+len(payload))
	binary.BigEndian.PutUint32(frame[0:4], uint32(len(payload)))
	binary.BigEndian.PutUint32(frame[4:8], crc32.ChecksumIEEE(payload))
	copy(frame[8:], payload)
	return frame, nil
}

func decodeVersionPayload(payload []byte) (VersionRecord, error) {
	reader := bytes.NewReader(payload)
	var keyLength uint16
	if err := binary.Read(reader, binary.BigEndian, &keyLength); err != nil {
		return VersionRecord{}, err
	}
	key := make([]byte, keyLength)
	if _, err := io.ReadFull(reader, key); err != nil {
		return VersionRecord{}, err
	}

	var version, logical, created, expires uint64
	if err := binary.Read(reader, binary.BigEndian, &version); err != nil {
		return VersionRecord{}, err
	}
	if err := binary.Read(reader, binary.BigEndian, &logical); err != nil {
		return VersionRecord{}, err
	}
	if err := binary.Read(reader, binary.BigEndian, &created); err != nil {
		return VersionRecord{}, err
	}
	if err := binary.Read(reader, binary.BigEndian, &expires); err != nil {
		return VersionRecord{}, err
	}

	var valueLength uint32
	if err := binary.Read(reader, binary.BigEndian, &valueLength); err != nil {
		return VersionRecord{}, err
	}
	value := make([]byte, valueLength)
	if _, err := io.ReadFull(reader, value); err != nil {
		return VersionRecord{}, err
	}

	var digestLength uint16
	if err := binary.Read(reader, binary.BigEndian, &digestLength); err != nil {
		return VersionRecord{}, err
	}
	digest := make([]byte, digestLength)
	if _, err := io.ReadFull(reader, digest); err != nil {
		return VersionRecord{}, err
	}
	if reader.Len() != 0 {
		return VersionRecord{}, errors.New("expiryguard: trailing bytes in version payload")
	}

	return VersionRecord{
		Key:               string(key),
		Version:           version,
		Logical:           logical,
		CreatedAtUnixNano: int64(created),
		ExpiresAtUnixNano: int64(expires),
		Value:             value,
		Digest:            string(digest),
	}, nil
}

func layerID(seq uint64) string { return fmt.Sprintf("L0-%010d", seq) }

func parseLayerSeq(id string) uint64 {
	index := strings.LastIndex(id, "-")
	if index < 0 || index == len(id)-1 {
		return 0
	}
	seq, err := strconv.ParseUint(id[index+1:], 10, 64)
	if err != nil {
		return 0
	}
	return seq
}

func writeAllFile(file *os.File, data []byte) error {
	for len(data) > 0 {
		n, err := file.Write(data)
		if err != nil {
			return err
		}
		if n <= 0 {
			return io.ErrShortWrite
		}
		data = data[n:]
	}
	return nil
}
