package diskbuffer

import (
	"encoding/binary"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"os"
	"time"
)

// LedgerState is the durable metadata snapshot stored in each ledger page.
//
// ReaderRecordID and AckedWatermark are the same contiguous global record
// watermark: every record with an ID at or below it has been explicitly acked.
// AckedRanges stores disjoint acknowledged intervals above that watermark so
// out-of-order acks survive a crash without redelivering those records.
type LedgerState struct {
	FormatVersion        int       `json:"format_version"`
	Sequence             uint64    `json:"sequence"`
	NextRecordID         uint64    `json:"next_record_id"`
	NextFileID           uint64    `json:"next_file_id"`
	WriteFileID          uint64    `json:"write_file_id"`
	ReaderFileID         uint64    `json:"reader_file_id"`
	ReaderRecordID       uint64    `json:"reader_record_id"`
	AckedWatermark       uint64    `json:"acked_watermark"`
	AckedRanges          []IDRange `json:"acked_ranges,omitempty"`
	AcceptedRecords      uint64    `json:"accepted_records"`
	AcceptedPayloadBytes int64     `json:"accepted_payload_bytes"`
	DroppedRecords       uint64    `json:"dropped_records"`
	DroppedPayloadBytes  int64     `json:"dropped_payload_bytes"`
	DroppedDiskBytes     int64     `json:"dropped_disk_bytes"`
	UpdatedAtUnixNano    int64     `json:"updated_at_unix_nano"`
}

type ledgerStore struct {
	dir   string
	paths [2]string
}

func newLedgerStore(dir string) *ledgerStore {
	return &ledgerStore{
		dir:   dir,
		paths: [2]string{ledgerPagePath(dir, 0), ledgerPagePath(dir, 1)},
	}
}

func (store *ledgerStore) load() (*LedgerState, error) {
	var best *LedgerState
	var pageErrors []error

	for _, path := range store.paths {
		state, err := readLedgerPage(path)
		if err != nil {
			if errors.Is(err, fs.ErrNotExist) {
				continue
			}
			pageErrors = append(pageErrors, err)
			continue
		}
		if best == nil || state.Sequence > best.Sequence {
			best = state
		}
	}

	if best != nil {
		return best, nil
	}
	if len(pageErrors) > 0 {
		return nil, errors.Join(pageErrors...)
	}
	return &LedgerState{FormatVersion: 1}, nil
}

// save writes the next snapshot to the opposite page. The temporary file is
// fsynced and atomically renamed, so the previous valid page remains available
// if a crash occurs while the new page is being switched in.
func (store *ledgerStore) save(state *LedgerState) error {
	state.Sequence++
	state.FormatVersion = 1
	state.UpdatedAtUnixNano = time.Now().UnixNano()

	payload, err := json.Marshal(state)
	if err != nil {
		return fmt.Errorf("encode ledger state: %w", err)
	}
	if uint64(len(payload)) > uint64(^uint32(0)) {
		return errors.New("ledger payload is too large")
	}

	slot := (state.Sequence - 1) % 2
	path := store.paths[slot]
	tmpPath := path + ".tmp"
	file, err := os.OpenFile(tmpPath, os.O_WRONLY|os.O_CREATE|os.O_TRUNC, 0o644)
	if err != nil {
		return fmt.Errorf("create ledger temporary page: %w", err)
	}

	header := make([]byte, ledgerHeaderSize)
	copy(header[0:8], ledgerMagic[:])
	binary.BigEndian.PutUint16(header[8:10], 1)
	binary.BigEndian.PutUint16(header[10:12], ledgerHeaderSize)
	binary.BigEndian.PutUint64(header[12:20], state.Sequence)
	binary.BigEndian.PutUint32(header[20:24], uint32(len(payload)))
	binary.BigEndian.PutUint32(header[24:28], checksumCRC32C(payload))
	binary.BigEndian.PutUint32(header[28:32], checksumCRC32C(header[:28]))

	writeFailed := false
	if err := writeFull(file, header); err != nil {
		writeFailed = true
		err = fmt.Errorf("write ledger header: %w", err)
	} else if err := writeFull(file, payload); err != nil {
		writeFailed = true
		err = fmt.Errorf("write ledger payload: %w", err)
	} else if err := file.Sync(); err != nil {
		writeFailed = true
		err = fmt.Errorf("sync ledger page: %w", err)
	}
	closeErr := file.Close()
	if writeFailed {
		_ = os.Remove(tmpPath)
		return err
	}
	if closeErr != nil {
		_ = os.Remove(tmpPath)
		return fmt.Errorf("close ledger page: %w", closeErr)
	}

	if err := os.Rename(tmpPath, path); err != nil {
		return fmt.Errorf("atomically switch ledger page: %w", err)
	}
	if err := syncDirectory(store.dir); err != nil {
		return fmt.Errorf("sync ledger directory: %w", err)
	}
	return nil
}

func readLedgerPage(path string) (*LedgerState, error) {
	file, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	defer file.Close()

	info, err := file.Stat()
	if err != nil {
		return nil, fmt.Errorf("stat ledger page: %w", err)
	}

	header := make([]byte, ledgerHeaderSize)
	if _, err := io.ReadFull(file, header); err != nil {
		return nil, fmt.Errorf("read ledger header %s: %w", path, err)
	}
	if string(header[0:8]) != string(ledgerMagic[:]) {
		return nil, fmt.Errorf("ledger page %s has bad magic", path)
	}
	if binary.BigEndian.Uint16(header[8:10]) != 1 ||
		binary.BigEndian.Uint16(header[10:12]) != ledgerHeaderSize {
		return nil, fmt.Errorf("ledger page %s has unsupported header", path)
	}
	expectedHeaderCRC := binary.BigEndian.Uint32(header[28:32])
	if checksumCRC32C(header[:28]) != expectedHeaderCRC {
		return nil, fmt.Errorf("ledger page %s header CRC mismatch", path)
	}

	sequence := binary.BigEndian.Uint64(header[12:20])
	payloadLen := int64(binary.BigEndian.Uint32(header[20:24]))
	if payloadLen > info.Size()-ledgerHeaderSize {
		return nil, fmt.Errorf("ledger page %s payload length exceeds file", path)
	}

	payload := make([]byte, payloadLen)
	if _, err := io.ReadFull(file, payload); err != nil {
		return nil, fmt.Errorf("read ledger payload %s: %w", path, err)
	}
	expectedPayloadCRC := binary.BigEndian.Uint32(header[24:28])
	if checksumCRC32C(payload) != expectedPayloadCRC {
		return nil, fmt.Errorf("ledger page %s payload CRC mismatch", path)
	}

	var state LedgerState
	if err := json.Unmarshal(payload, &state); err != nil {
		return nil, fmt.Errorf("decode ledger state %s: %w", path, err)
	}
	state.Sequence = sequence
	return &state, nil
}
