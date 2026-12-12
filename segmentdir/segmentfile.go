package segmentdir

import (
	"fmt"
	"os"
	"path/filepath"
)

// WriteSegmentFile atomically writes data to a new segment file named name in
// the directory root. The data is written to a temporary file and renamed into
// place, so readers never observe a partial file. When
// Config.SegmentFileSync is set the file is fsynced before the rename.
//
// It is a convenience helper; applications that own their own segment storage
// may ignore it and simply pass the resulting base name to Register/Commit.
func (d *Directory) WriteSegmentFile(name string, data []byte) error {
	if !isBaseName(name) {
		return fmt.Errorf("segmentdir: invalid segment file name %q", name)
	}
	final := filepath.Join(d.root, name)
	tmp, err := os.CreateTemp(d.root, ".seg-*.tmp")
	if err != nil {
		return err
	}
	tmpName := tmp.Name()
	if _, err := tmp.Write(data); err != nil {
		tmp.Close()
		os.Remove(tmpName)
		return err
	}
	if d.cfg.SegmentFileSync {
		if err := tmp.Sync(); err != nil {
			tmp.Close()
			os.Remove(tmpName)
			return err
		}
	}
	if err := tmp.Close(); err != nil {
		os.Remove(tmpName)
		return err
	}
	if err := os.Rename(tmpName, final); err != nil {
		os.Remove(tmpName)
		return err
	}
	return fsyncDir(d.root)
}
