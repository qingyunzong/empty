package snapref

import (
	"encoding/binary"
	"fmt"
	"hash/crc32"
	"io"
	"os"
	"path/filepath"
)

type checkpointData struct {
	globalVersion  uint64
	durableVersion uint64
	watermark      uint64
	nextID         uint64
	views          map[uint64]uint64
}

// recover loads the checkpoint (if any), replays the journal, truncates any
// torn tail and repopulates shard maps / atomics.
func (m *Manager) recover() error {
	cp, err := m.loadCheckpoint()
	if err != nil {
		return err
	}

	views := make(map[uint64]uint64)
	var globalV, durableV, watermark, nextID uint64
	if cp != nil {
		globalV = cp.globalVersion
		durableV = cp.durableVersion
		watermark = cp.watermark
		nextID = cp.nextID
		for id, ver := range cp.views {
			views[id] = ver
		}
	}

	torn, err := m.replayJournal(views, &globalV, &nextID)
	if err != nil {
		return err
	}
	if torn > 0 {
		m.cntTorn.Add(uint64(torn))
	}

	// Monotonicity: durable version cannot exceed global, and never regresses.
	if durableV > globalV {
		durableV = globalV
	}

	// Conservation: every live view must pin an existing global version.
	for id, ver := range views {
		if ver > globalV {
			return fmt.Errorf("%w: view %d pins version %d above global %d",
				ErrCorrupt, id, ver, globalV)
		}
	}

	for id, ver := range views {
		s := m.shards[id%m.shardsN]
		s.views[id] = ver
	}

	m.globalVersion.Store(globalV)
	m.durableVersion.Store(durableV)
	m.safeWatermark.Store(watermark)
	m.nextID.Store(nextID)
	return nil
}

func (m *Manager) loadCheckpoint() (*checkpointData, error) {
	path := filepath.Join(m.dir, checkpointName)
	data, err := os.ReadFile(path)
	if os.IsNotExist(err) {
		return nil, nil
	}
	if err != nil {
		return nil, fmt.Errorf("snapref: read checkpoint: %w", err)
	}

	fixed := ckptHdrLen + 32 // header + global/durable/watermark/nextID
	if len(data) < fixed+4 {
		return nil, fmt.Errorf("%w: checkpoint too short", ErrCorrupt)
	}
	if binary.BigEndian.Uint32(data[0:4]) != ckptMagic {
		return nil, fmt.Errorf("%w: bad checkpoint magic", ErrCorrupt)
	}
	if binary.BigEndian.Uint32(data[4:8]) != ckptVersion {
		return nil, fmt.Errorf("%w: unsupported checkpoint version", ErrCorrupt)
	}
	n := binary.BigEndian.Uint32(data[8:12])
	wantLen := fixed + int(n)*16 + 4
	if len(data) != wantLen {
		return nil, fmt.Errorf("%w: checkpoint length mismatch (got %d want %d)",
			ErrCorrupt, len(data), wantLen)
	}

	storedCsum := binary.BigEndian.Uint32(data[len(data)-4:])
	if crc32.ChecksumIEEE(data[:len(data)-4]) != storedCsum {
		return nil, fmt.Errorf("%w: checkpoint checksum mismatch", ErrCorrupt)
	}

	cp := &checkpointData{views: make(map[uint64]uint64, n)}
	off := ckptHdrLen
	cp.globalVersion = binary.BigEndian.Uint64(data[off:])
	cp.durableVersion = binary.BigEndian.Uint64(data[off+8:])
	cp.watermark = binary.BigEndian.Uint64(data[off+16:])
	cp.nextID = binary.BigEndian.Uint64(data[off+24:])
	off += 32
	for i := uint32(0); i < n; i++ {
		id := binary.BigEndian.Uint64(data[off:])
		ver := binary.BigEndian.Uint64(data[off+8:])
		cp.views[id] = ver
		off += 16
	}
	return cp, nil
}

// replayJournal applies every intact frame to state, truncates the file at the
// first torn/invalid frame and returns how many torn frames were discarded.
func (m *Manager) replayJournal(
	views map[uint64]uint64, globalV, nextID *uint64,
) (int, error) {
	path := filepath.Join(m.dir, journalName)
	f, err := os.OpenFile(path, os.O_RDWR, 0o644)
	if os.IsNotExist(err) {
		return 0, nil
	}
	if err != nil {
		return 0, fmt.Errorf("snapref: open journal for recovery: %w", err)
	}
	defer f.Close()

	frame := make([]byte, frameLen)
	var validOff int64
	torn := 0
	var pendingReg uint64 // id awaiting its frameRegisterVer partner

	for {
		off, err := f.Seek(0, io.SeekCurrent)
		if err != nil {
			return torn, err
		}
		nr, err := io.ReadFull(f, frame)
		if err == io.EOF || (err == io.ErrUnexpectedEOF && nr == 0) {
			break // clean end of journal
		}
		if err == io.ErrUnexpectedEOF {
			torn++ // partial frame: classic half-write tail
			break
		}
		if err != nil {
			return torn, fmt.Errorf("snapref: journal read: %w", err)
		}

		if binary.BigEndian.Uint32(frame[0:4]) != frameMagic {
			torn++
			break
		}
		wantCsum := crc32.ChecksumIEEE(frame[:16])
		if binary.BigEndian.Uint32(frame[16:20]) != wantCsum {
			torn++
			break
		}

		typ := frame[4]
		arg := binary.BigEndian.Uint64(frame[8:16])
		switch typ {
		case frameAdvance:
			if arg > *globalV {
				*globalV = arg
			}
		case frameRelease:
			delete(views, arg)
		case frameRegister:
			pendingReg = arg
		case frameRegisterVer:
			if pendingReg == 0 {
				torn++
				return truncateAndReturn(f, validOff, torn)
			}
			views[pendingReg] = arg
			if pendingReg > *nextID {
				*nextID = pendingReg
			}
			pendingReg = 0
		default:
			torn++
			return truncateAndReturn(f, validOff, torn)
		}
		validOff = off + int64(frameLen)
	}

	return truncateAndReturn(f, validOff, torn)
}

func truncateAndReturn(f *os.File, validOff int64, torn int) (int, error) {
	size, err := f.Seek(0, io.SeekEnd)
	if err != nil {
		return torn, err
	}
	if size != validOff {
		if err := f.Truncate(validOff); err != nil {
			return torn, fmt.Errorf("snapref: truncate torn tail: %w", err)
		}
		if err := f.Sync(); err != nil {
			return torn, fmt.Errorf("snapref: fsync after truncation: %w", err)
		}
		if err := fsyncDir(f.Name()); err != nil {
			return torn, err
		}
	}
	return torn, nil
}

// fsyncDir flushes directory metadata (needed after rename/truncate).
func fsyncDir(path string) error {
	dir, err := os.Open(filepath.Dir(path))
	if err != nil {
		return fmt.Errorf("snapref: open directory for fsync: %w", err)
	}
	defer dir.Close()
	if err := dir.Sync(); err != nil {
		return fmt.Errorf("snapref: fsync directory: %w", err)
	}
	return nil
}
