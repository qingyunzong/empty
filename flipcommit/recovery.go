package flipcommit

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"io"
	"os"
	"path/filepath"
)

// recoverLocked is the restart convergence routine. It is safe to call
// repeatedly: every published artifact is rewritten only when stale and
// every sweep is idempotent. Caller holds e.mu (or no other goroutine has
// the engine yet, as in Open).
func (e *Engine) recoverLocked(_ context.Context) (ReconcileReport, error) {
	report := ReconcileReport{}

	records, validEnd, err := scanLog(filepath.Join(e.root, fileLog))
	if err != nil {
		return report, err
	}
	fileInfo, statErr := e.logFile.Stat()
	if statErr != nil {
		return report, statErr
	}
	logSize := fileInfo.Size()
	if validEnd < logSize {
		report.TornTailBytes = logSize - validEnd
		report.TornTailTruncated = true
		if err := e.logFile.Truncate(validEnd); err != nil {
			return report, err
		}
		if _, err := e.logFile.Seek(0, io.SeekEnd); err != nil {
			return report, err
		}
	}
	e.commits = records
	report.ReplayedCommits = len(records)

	if len(records) == 0 {
		manifest, err := e.loadCurrentManifest()
		if err != nil {
			return report, err
		}
		e.current = manifest
		histogram, err := e.loadHistogram()
		if err != nil {
			return report, err
		}
		e.hist = histogram
		cleanup, err := e.cleanupLocked()
		if err != nil {
			return report, err
		}
		report.Cleanup = cleanup
		report.FinalVersion = manifest.Version
		e.lastReport = report
		return report, nil
	}

	last := records[len(records)-1]
	e.current = &last.Manifest

	pointerFixed, manifestRewritten, err := e.publishCommittedManifest(last)
	if err != nil {
		return report, err
	}
	report.PointerFixed = pointerFixed
	report.ManifestFileRewritten = manifestRewritten

	advance, err := e.advanceHistogramLocked(records)
	if err != nil {
		return report, err
	}
	report.HistCaughtFrom = advance.from
	report.HistRebuilt = advance.rebuilt
	report.HistDrift = advance.drift

	cleanup, err := e.cleanupLocked()
	if err != nil {
		return report, err
	}
	report.Cleanup = cleanup
	report.FinalVersion = last.Version
	e.lastReport = report
	return report, nil
}

func (e *Engine) loadCurrentManifest() (*Manifest, error) {
	pointerData, err := os.ReadFile(e.pointerPath())
	if err != nil {
		return nil, err
	}
	var pointer Pointer
	if err := json.Unmarshal(pointerData, &pointer); err != nil {
		return nil, fmt.Errorf("%w: parse pointer: %v", ErrInconsistent, err)
	}
	manifestPath := filepath.Join(e.root, filepath.FromSlash(pointer.Manifest))
	data, err := os.ReadFile(manifestPath)
	if err != nil {
		return nil, err
	}
	if pointer.SHA256 != "" {
		sum := sha256.Sum256(data)
		if hex.EncodeToString(sum[:]) != pointer.SHA256 {
			return nil, fmt.Errorf("%w: manifest checksum mismatch for %s", ErrInconsistent, pointer.Manifest)
		}
	}
	var manifest Manifest
	if err := json.Unmarshal(data, &manifest); err != nil {
		return nil, fmt.Errorf("%w: parse manifest: %v", ErrInconsistent, err)
	}
	return &manifest, nil
}

// publishCommittedManifest ensures the immutable manifest payload and the
// MANIFEST pointer both reflect the given committed record. Returns
// whether either file had to be (re)written.
func (e *Engine) publishCommittedManifest(record CommitRecord) (pointerFixed bool, fileRewritten bool, err error) {
	data, err := marshalIndent(record.Manifest)
	if err != nil {
		return false, false, err
	}
	manifestPath := e.manifestPath(record.Version)
	if existing, readErr := os.ReadFile(manifestPath); readErr != nil || !equalBytes(existing, data) {
		if writeErr := atomicWriteFile(manifestPath, data, 0o644); writeErr != nil {
			return false, false, writeErr
		}
		fileRewritten = true
	}
	sum := sha256.Sum256(data)
	pointer := Pointer{
		Version:  record.Version,
		Manifest: relToRoot(e.root, manifestPath),
		SHA256:   hex.EncodeToString(sum[:]),
	}
	pointerData, err := marshalIndent(pointer)
	if err != nil {
		return fileRewritten, false, err
	}
	if existing, readErr := os.ReadFile(e.pointerPath()); readErr != nil || !equalBytes(existing, pointerData) {
		if writeErr := atomicWriteFile(e.pointerPath(), pointerData, 0o644); writeErr != nil {
			return fileRewritten, false, writeErr
		}
		pointerFixed = true
	}
	return pointerFixed, fileRewritten, nil
}

// flipPointerLocked publishes the manifest payload and atomically swaps the
// MANIFEST pointer. The CutPointerFlip hook runs only after the flip is
// durable, modeling "manifest flipped, statistics not yet updated".
func (e *Engine) flipPointerLocked(record CommitRecord) error {
	if _, _, err := e.publishCommittedManifest(record); err != nil {
		return err
	}
	return e.faults.Cut(CutPointerFlip)
}

// appendCommit encodes and durably appends the flip frame. The boolean
// result reports whether the commit point (fsync of the frame) was
// reached, so callers know whether pre-commit artifact rollback is valid.
func (e *Engine) appendCommit(record *CommitRecord) (durable bool, err error) {
	frame, err := encodeFrame(record)
	if err != nil {
		return false, err
	}
	if err := e.faults.Cut(CutLogAppend); err != nil {
		return false, err
	}
	if mode, damaged := e.faults.LogTailFault(); damaged {
		switch mode {
		case FaultTornLog:
			partial := frame
			if len(frame) > 4 {
				partial = frame[:len(frame)/2]
			}
			if _, writeErr := e.logFile.Write(partial); writeErr != nil {
				return false, writeErr
			}
			if syncErr := e.logFile.Sync(); syncErr != nil {
				return false, syncErr
			}
		case FaultCorruptLog:
			badFrame := append([]byte(nil), frame...)
			// Payload begins at offset frameHeaderSize; flip a payload
			// byte so the embedded CRC no longer validates.
			if len(badFrame) > frameHeaderSize+2 {
				badFrame[frameHeaderSize+2] ^= 0xFF
			}
			if _, writeErr := e.logFile.Write(badFrame); writeErr != nil {
				return false, writeErr
			}
			if syncErr := e.logFile.Sync(); syncErr != nil {
				return false, syncErr
			}
		}
		e.abruptClose()
		return false, ErrSimulatedCrash
	}
	if err := writeFull(e.logFile, frame); err != nil {
		return false, err
	}
	if err := e.logFile.Sync(); err != nil {
		return false, err
	}
	if err := e.faults.Cut(CutLogCommitted); err != nil {
		return true, err
	}
	return true, nil
}

// retireLocked removes the old table paths recorded by the commit. The
// sweep in cleanupLocked is the idempotent fallback for paths left behind
// by a crash mid-retire.
func (e *Engine) retireLocked(record CommitRecord) error {
	for _, rel := range record.Retire {
		if err := os.Remove(e.tableAbs(rel)); err != nil && !os.IsNotExist(err) {
			return err
		}
		if err := e.faults.Cut(CutRetire); err != nil {
			return err
		}
	}
	return syncDir(e.rootPath(dirTables))
}

func equalBytes(a, b []byte) bool {
	if len(a) != len(b) {
		return false
	}
	for i := range a {
		if a[i] != b[i] {
			return false
		}
	}
	return true
}
