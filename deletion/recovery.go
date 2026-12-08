package deletion

import (
	"fmt"
	"os"
)

// recoverWAL opens (or creates) the WAL, replays every intact frame against
// the in-memory state and truncates any torn tail so the log ends on an exact
// record boundary. This is the "aligned recovery" half of the package: a
// partially written frame from a power cut can never be mistaken for a
// committed delete, and every CRC-valid frame is guaranteed to be applied.
func (s *Store) recoverWAL() (Stats, error) {
	stats := Stats{}

	data, created, err := s.readOrCreateWAL()
	if err != nil {
		return stats, err
	}
	if len(data) < walHeaderLen || binaryWalMagic(data) != walMagic {
		// A torn header carries no committed frame: discard and rewrite it.
		if err := s.rewriteWALHeader(); err != nil {
			return stats, err
		}
		stats.TornTailTruncated = true
		// Any bytes beyond the unreadable header cannot be framed safely;
		// truncate them when the loop exits at the header boundary.
		data = data[:minInt(len(data), walHeaderLen)]
	}

	pos := int64(walHeaderLen)
	lastGood := int64(walHeaderLen)
	for int(pos) < len(data) {
		rec, n, err := decodeWalRecord(data[pos:])
		if err == errTornRecord {
			// Only legal at the physical end of the log: a crashed write left
			// a partial frame. Everything before pos is committed and stays.
			stats.TornTailTruncated = true
			break
		}
		if err != nil {
			// CRC failure inside the file means durable storage was lost or
			// overwritten; truncating here could silently drop committed
			// deletes, so fail loudly instead of risking resurrection.
			return stats, fmt.Errorf("replay at offset %d: %w", pos, err)
		}
		if rec.seq <= s.seq {
			// Already covered by the loaded snapshot (includes checkpoint
			// markers sharing the snapshot sequence).
			pos += int64(n)
			lastGood = pos
			continue
		}
		if rec.seq != s.seq+1 {
			return stats, fmt.Errorf("%w: expected seq %d, got %d at offset %d",
				errVersionMismatch, s.seq+1, rec.seq, pos)
		}
		if rec.typ != recCheckpointV1 {
			if err := s.applyRecord(rec); err != nil {
				return stats, fmt.Errorf("replay at offset %d: %w", pos, err)
			}
			stats.RecordsReplayed++
		}
		s.seq = rec.seq
		pos += int64(n)
		lastGood = pos
	}

	if stats.TornTailTruncated && lastGood < int64(len(data)) {
		if err := s.truncateWAL(lastGood); err != nil {
			return stats, err
		}
	}

	// Reopen the live handle positioned for appending.
	wal, err := s.openLiveWAL(created)
	if err != nil {
		return stats, err
	}
	s.wal = wal
	stats.LastGoodOffset = lastGood
	stats.LastSeq = s.seq
	stats.SnapshotLoaded = s.snapshotLoaded
	stats.SnapshotSeq = s.snapshotSeq
	return stats, nil
}

// applyRecord decodes one committed frame and merges it into memory.
func (s *Store) applyRecord(rec walRecord) error {
	switch rec.flag {
	case flagRows:
		rows, err := decodeRows(rec.payload)
		if err != nil {
			return err
		}
		return s.applyRows(rec.blockID, rec.blockVersion, rows)
	case flagBitmap:
		words, err := decodeWords(rec.payload)
		if err != nil {
			return err
		}
		b := s.blockLocked(rec.blockID)
		if rec.blockVersion != 0 && rec.blockVersion <= b.version {
			return fmt.Errorf("%w: block %s record version %d <= current %d",
				errVersionMismatch, rec.blockID, rec.blockVersion, b.version)
		}
		b.words = overlayWords(b.words, words)
		b.version = rec.blockVersion
		return nil
	default:
		return fmt.Errorf("%w: unknown payload flag %d", errCorruptPayload, rec.flag)
	}
}

// readOrCreateWAL returns the raw WAL bytes, reporting created=true when the
// file did not exist and a fresh header was written.
func (s *Store) readOrCreateWAL() (data []byte, created bool, err error) {
	data, err = osReadFile(s.walPath)
	if err == nil {
		return data, false, nil
	}
	if !os.IsNotExist(err) {
		return nil, false, fmt.Errorf("read WAL: %w", err)
	}
	if err := s.faultHook(FaultWALCreate, 0); err != nil {
		return nil, false, fmt.Errorf("fault injection at %s: %w", FaultWALCreate, err)
	}
	f, err := os.OpenFile(s.walPath, os.O_CREATE|os.O_RDWR|os.O_EXCL, 0o600)
	if err != nil {
		return nil, false, fmt.Errorf("create WAL: %w", err)
	}
	hdr := makeWALHeader()
	if _, err := f.Write(hdr); err != nil {
		f.Close()
		return nil, false, fmt.Errorf("init WAL header: %w", err)
	}
	if err := f.Sync(); err != nil {
		f.Close()
		return nil, false, fmt.Errorf("sync new WAL: %w", err)
	}
	if err := f.Close(); err != nil {
		return nil, false, err
	}
	return hdr, true, nil
}

// rewriteWALHeader resets a file whose own header was torn.
func (s *Store) rewriteWALHeader() error {
	f, err := os.OpenFile(s.walPath, os.O_CREATE|os.O_RDWR|os.O_TRUNC, 0o600)
	if err != nil {
		return fmt.Errorf("rewrite WAL: %w", err)
	}
	defer f.Close()
	if _, err := f.Write(makeWALHeader()); err != nil {
		return fmt.Errorf("rewrite WAL header: %w", err)
	}
	return f.Sync()
}

// truncateWAL cuts the file back to the last valid boundary and fsyncs it.
func (s *Store) truncateWAL(offset int64) error {
	f, err := os.OpenFile(s.walPath, os.O_RDWR, 0o600)
	if err != nil {
		return fmt.Errorf("truncate WAL: %w", err)
	}
	defer f.Close()
	if err := f.Truncate(offset); err != nil {
		return fmt.Errorf("truncate WAL: %w", err)
	}
	return f.Sync()
}

// openLiveWAL opens the append handle, honoring the test seam for torn writes.
func (s *Store) openLiveWAL(created bool) (WALFile, error) {
	if s.opts.OpenWAL != nil {
		return s.opts.OpenWAL(s.walPath, os.O_CREATE|os.O_RDWR|os.O_APPEND, 0o600)
	}
	f, err := os.OpenFile(s.walPath, os.O_CREATE|os.O_RDWR|os.O_APPEND, 0o600)
	if err != nil {
		return nil, fmt.Errorf("open live WAL: %w", err)
	}
	return f, nil
}

func makeWALHeader() []byte {
	hdr := make([]byte, walHeaderLen)
	binaryPutWalMagic(hdr, walMagic)
	binaryPutU32(hdr[4:], walVersion)
	return hdr
}
