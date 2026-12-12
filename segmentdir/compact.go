package segmentdir

import (
	"os"
	"path/filepath"
)

// Checkpoint rewrites the manifest as a single compact record containing
// exactly the current active segments, then atomically replaces the old
// manifest. It bounds journal growth. Obsolete segments and their files are
// unaffected; they continue to be reclaimed lazily.
//
// The replacement uses write-temp-file + fsync + rename + directory fsync, so
// a crash at any point leaves either the old manifest or the new one intact.
func (d *Directory) Checkpoint() error {
	// Serialize checkpoints against each other. Individual Register/Commit
	// calls remain concurrent; the journal's own lock orders their appends.
	d.checkpointMu.Lock()
	defer d.checkpointMu.Unlock()
	d.mu.Lock()
	if d.closed {
		d.mu.Unlock()
		return ErrClosed
	}
	active := make([]Segment, 0, len(d.active))
	for _, id := range d.active {
		active = append(active, d.entries[id].seg.Clone())
	}
	gen := d.gen
	d.mu.Unlock()

	payload := encodeCheckpoint(gen, active)
	tmpPath := filepath.Join(d.root, manifestTmp)
	finalPath := filepath.Join(d.root, manifestName)

	f, err := os.OpenFile(tmpPath, os.O_RDWR|os.O_CREATE|os.O_TRUNC, 0o600)
	if err != nil {
		return err
	}
	if _, err := f.WriteString(manifestMagic); err != nil {
		f.Close()
		os.Remove(tmpPath)
		return err
	}
	frame := buildFrame(make([]byte, 0, len(manifestMagic)+len(payload)+32), payload)
	if _, err := f.Write(frame); err != nil {
		f.Close()
		os.Remove(tmpPath)
		return err
	}
	if err := f.Sync(); err != nil {
		f.Close()
		os.Remove(tmpPath)
		return err
	}
	if err := f.Close(); err != nil {
		os.Remove(tmpPath)
		return err
	}
	if err := os.Rename(tmpPath, finalPath); err != nil {
		os.Remove(tmpPath)
		return err
	}
	if err := fsyncDir(d.root); err != nil {
		return err
	}

	j, err := openJournal(d.root)
	if err != nil {
		return err
	}
	d.j.mu.Lock()
	old := d.j.f
	d.j.f = j.f
	d.j.off = j.off
	d.j.mu.Unlock()
	return old.Close()
}
