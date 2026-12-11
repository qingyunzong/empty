package compilecache

import (
	"encoding/binary"
	"hash/crc32"
	"io"
	"os"
	"path/filepath"
)

const (
	snapshotMagic   = "CCSNAP01"
	snapshotVersion = uint32(1)
)

type snapshotState struct {
	sequence           uint64
	entries            []Entry
	deadKeys           []Key
	fellBackToPrevious bool
}

func snapshotPath(dir string) string { return filepath.Join(dir, "snapshot") }
func previousSnapshotPath(dir string) string {
	return filepath.Join(dir, "snapshot.prev")
}
func temporarySnapshotPath(dir string) string {
	return filepath.Join(dir, "snapshot.tmp")
}
func walPath(dir string) string  { return filepath.Join(dir, "wal.log") }
func lockPath(dir string) string { return filepath.Join(dir, "LOCK") }

func encodeSnapshot(sequence uint64, entries []Entry, deadKeys []Key) []byte {
	buffer := make([]byte, 0, 64+len(entries)*128)
	buffer = append(buffer, snapshotMagic...)
	buffer = binary.BigEndian.AppendUint32(buffer, snapshotVersion)
	buffer = binary.BigEndian.AppendUint64(buffer, sequence)
	buffer = binary.BigEndian.AppendUint32(buffer, uint32(len(entries)))
	for index := range entries {
		payload := encodeEntryPayload(&entries[index])
		buffer = binary.BigEndian.AppendUint32(buffer, uint32(len(payload)))
		buffer = append(buffer, payload...)
	}
	buffer = binary.BigEndian.AppendUint32(buffer, uint32(len(deadKeys)))
	for _, key := range deadKeys {
		buffer = appendKey(buffer, key)
	}
	checksum := crc32.ChecksumIEEE(buffer)
	buffer = binary.BigEndian.AppendUint32(buffer, checksum)
	return buffer
}

func readSnapshot(path string) (*snapshotState, error) {
	file, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	defer file.Close()

	checksum := crc32.NewIEEE()
	reader := io.TeeReader(file, checksum)

	var magic [len(snapshotMagic)]byte
	if _, err := io.ReadFull(reader, magic[:]); err != nil {
		return nil, err
	}
	if string(magic[:]) != snapshotMagic {
		return nil, ErrSnapshotCorrupt
	}

	var version uint32
	if err := binary.Read(reader, binary.BigEndian, &version); err != nil {
		return nil, err
	}
	if version != snapshotVersion {
		return nil, ErrSnapshotCorrupt
	}

	var sequence uint64
	if err := binary.Read(reader, binary.BigEndian, &sequence); err != nil {
		return nil, err
	}

	var entryCount uint32
	if err := binary.Read(reader, binary.BigEndian, &entryCount); err != nil {
		return nil, err
	}
	if uint64(entryCount) > 100_000_000 {
		return nil, ErrSnapshotCorrupt
	}

	state := &snapshotState{sequence: sequence, entries: make([]Entry, 0, entryCount)}
	for index := uint32(0); index < entryCount; index++ {
		var payloadLength uint32
		if err := binary.Read(reader, binary.BigEndian, &payloadLength); err != nil {
			return nil, err
		}
		if uint64(payloadLength) > maxPayloadLen {
			return nil, ErrSnapshotCorrupt
		}
		payload := make([]byte, payloadLength)
		if _, err := io.ReadFull(reader, payload); err != nil {
			return nil, err
		}
		entry, err := decodeEntryPayload(payload)
		if err != nil {
			return nil, err
		}
		state.entries = append(state.entries, entry)
	}

	var deadCount uint32
	if err := binary.Read(reader, binary.BigEndian, &deadCount); err != nil {
		return nil, err
	}
	if uint64(deadCount) > 100_000_000 {
		return nil, ErrSnapshotCorrupt
	}
	state.deadKeys = make([]Key, 0, deadCount)
	for index := uint32(0); index < deadCount; index++ {
		var keyLength uint32
		if err := binary.Read(reader, binary.BigEndian, &keyLength); err != nil {
			return nil, err
		}
		if keyLength > maxKeyLen {
			return nil, ErrSnapshotCorrupt
		}
		rawKey := make([]byte, keyLength)
		if _, err := io.ReadFull(reader, rawKey); err != nil {
			return nil, err
		}
		state.deadKeys = append(state.deadKeys, Key(rawKey))
	}

	var expectedChecksum uint32
	if err := binary.Read(file, binary.BigEndian, &expectedChecksum); err != nil {
		return nil, err
	}
	if checksum.Sum32() != expectedChecksum {
		return nil, ErrSnapshotCorrupt
	}

	var trailing [1]byte
	n, err := file.Read(trailing[:])
	if n != 0 || (err != nil && err != io.EOF) {
		return nil, ErrSnapshotCorrupt
	}
	return state, nil
}

func loadLatestSnapshot(dir string) (*snapshotState, bool, error) {
	current, err := readSnapshot(snapshotPath(dir))
	if err == nil {
		return current, false, nil
	}
	if !os.IsNotExist(err) {
		previous, previousErr := readSnapshot(previousSnapshotPath(dir))
		if previousErr == nil {
			previous.fellBackToPrevious = true
			return previous, true, nil
		}
		if os.IsNotExist(previousErr) {
			return nil, false, err
		}
		return nil, false, previousErr
	}

	previous, previousErr := readSnapshot(previousSnapshotPath(dir))
	if previousErr == nil {
		previous.fellBackToPrevious = true
		return previous, true, nil
	}
	if os.IsNotExist(previousErr) {
		return nil, false, nil
	}
	return nil, false, previousErr
}

func syncDirectory(dir string) error {
	directory, err := os.Open(dir)
	if err != nil {
		return err
	}
	defer directory.Close()
	return directory.Sync()
}

func publishSnapshot(dir string, data []byte) error {
	temporary := temporarySnapshotPath(dir)
	current := snapshotPath(dir)
	previous := previousSnapshotPath(dir)

	file, err := os.OpenFile(temporary, os.O_WRONLY|os.O_CREATE|os.O_TRUNC, 0o600)
	if err != nil {
		return err
	}
	if _, err := file.Write(data); err != nil {
		_ = file.Close()
		return err
	}
	if err := file.Sync(); err != nil {
		_ = file.Close()
		return err
	}
	if err := file.Close(); err != nil {
		return err
	}

	if err := os.Remove(previous); err != nil && !os.IsNotExist(err) {
		return err
	}
	if _, err := os.Stat(current); err == nil {
		if err := os.Rename(current, previous); err != nil {
			return err
		}
	} else if !os.IsNotExist(err) {
		return err
	}

	if err := os.Rename(temporary, current); err != nil {
		return err
	}
	if err := syncDirectory(dir); err != nil {
		return err
	}

	_ = os.Remove(previous)
	_ = syncDirectory(dir)
	return nil
}
