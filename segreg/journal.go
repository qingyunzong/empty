package segreg

import (
	"bufio"
	"encoding/json"
	"io"
	"os"
	"path/filepath"
	"strconv"
)

// manifestData is the persisted active-segment table.
type manifestData struct {
	Version int  `json:"version"`
	Live    []ID `json:"live"`
}

// retireRecord is one journal line describing a pending physical deletion.
type retireRecord struct {
	ID         ID     `json:"id"`
	Generation uint64 `json:"generation"`
}

func segmentPath(dir string, id ID) string {
	return filepath.Join(dir, segPrefix+strconv.FormatUint(uint64(id), 10)+segSuffix)
}

// writeManifestLocked atomically rewrites the manifest with the current
// active table. Caller holds r.mu.
func (r *Registry) writeManifestLocked() error {
	data := manifestData{Version: 1, Live: append([]ID(nil), r.activeIDs...)}
	return writeAtomicJSON(filepath.Join(r.dir, manifestName), data)
}

func writeAtomicJSON(path string, v any) error {
	tmp := path + ".tmp"
	f, err := os.OpenFile(tmp, os.O_CREATE|os.O_WRONLY|os.O_TRUNC, 0o644)
	if err != nil {
		return err
	}
	enc := json.NewEncoder(f)
	if err := enc.Encode(v); err != nil {
		_ = f.Close()
		_ = os.Remove(tmp)
		return err
	}
	if err := f.Sync(); err != nil {
		_ = f.Close()
		_ = os.Remove(tmp)
		return err
	}
	if err := f.Close(); err != nil {
		_ = os.Remove(tmp)
		return err
	}
	return os.Rename(tmp, path)
}

// writeAtomicJournalLines atomically replaces a JSON-lines journal.
func writeAtomicJournalLines(path string, records []retireRecord) error {
	tmp := path + ".tmp"
	f, err := os.OpenFile(tmp, os.O_CREATE|os.O_WRONLY|os.O_TRUNC, 0o644)
	if err != nil {
		return err
	}
	bw := bufio.NewWriter(f)
	enc := json.NewEncoder(bw)
	for _, rec := range records {
		if err := enc.Encode(rec); err != nil {
			_ = f.Close()
			_ = os.Remove(tmp)
			return err
		}
	}
	if err := bw.Flush(); err != nil {
		_ = f.Close()
		_ = os.Remove(tmp)
		return err
	}
	if err := f.Sync(); err != nil {
		_ = f.Close()
		_ = os.Remove(tmp)
		return err
	}
	if err := f.Close(); err != nil {
		_ = os.Remove(tmp)
		return err
	}
	return os.Rename(tmp, path)
}

// appendJournalLocked durably records newly retired segments before the
// manifest drops them, so a crash always leaves enough information to sweep.
// Caller holds r.mu.
func (r *Registry) appendJournalLocked(records []retireRecord) error {
	if r.journal == nil {
		return ErrClosed
	}
	r.journalMu.Lock()
	defer r.journalMu.Unlock()

	bw := bufio.NewWriter(r.journal)
	enc := json.NewEncoder(bw)
	for _, rec := range records {
		if err := enc.Encode(rec); err != nil {
			return err
		}
	}
	if err := bw.Flush(); err != nil {
		return err
	}
	return r.journal.Sync()
}

// rewriteJournalLocked rewrites the journal with the entries still pending,
// dropping reaped ids atomically. Caller holds r.mu.
func (r *Registry) rewriteJournalLocked() error {
	if r.journal == nil {
		return nil
	}
	r.journalMu.Lock()
	defer r.journalMu.Unlock()

	tmp := filepath.Join(r.dir, journalName+".tmp")
	f, err := os.OpenFile(tmp, os.O_CREATE|os.O_WRONLY|os.O_TRUNC, 0o644)
	if err != nil {
		return err
	}
	bw := bufio.NewWriter(f)
	enc := json.NewEncoder(bw)
	for _, entry := range r.retired {
		if err := enc.Encode(retireRecord{ID: entry.id, Generation: entry.gen}); err != nil {
			_ = f.Close()
			_ = os.Remove(tmp)
			return err
		}
	}
	if err := bw.Flush(); err != nil {
		_ = f.Close()
		_ = os.Remove(tmp)
		return err
	}
	if err := f.Sync(); err != nil {
		_ = f.Close()
		_ = os.Remove(tmp)
		return err
	}
	if err := f.Close(); err != nil {
		_ = os.Remove(tmp)
		return err
	}
	if err := os.Rename(tmp, r.journal.Name()); err != nil {
		_ = os.Remove(tmp)
		return err
	}

	// Re-open the renamed journal on the same descriptor position.
	jf, err := os.OpenFile(r.journal.Name(), os.O_CREATE|os.O_RDWR|os.O_APPEND, 0o644)
	if err != nil {
		return err
	}
	old := r.journal
	r.journal = jf
	return old.Close()
}

func readJournal(path string) (map[ID]uint64, error) {
	pending := make(map[ID]uint64)
	f, err := os.Open(path)
	if err != nil {
		if os.IsNotExist(err) {
			return pending, nil
		}
		return nil, err
	}
	defer f.Close()

	dec := json.NewDecoder(f)
	for {
		var rec retireRecord
		if err := dec.Decode(&rec); err != nil {
			if err == io.EOF {
				break
			}
			return nil, err
		}
		pending[rec.ID] = rec.Generation
	}
	return pending, nil
}

func readManifest(path string) ([]ID, error) {
	f, err := os.Open(path)
	if err != nil {
		if os.IsNotExist(err) {
			return nil, nil
		}
		return nil, err
	}
	defer f.Close()
	var data manifestData
	if err := json.NewDecoder(f).Decode(&data); err != nil {
		return nil, err
	}
	return data.Live, nil
}
