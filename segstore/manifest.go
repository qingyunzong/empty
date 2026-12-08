package segstore

import (
	"encoding/json"
	"fmt"
	"hash/crc32"
	"os"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
)

const (
	manifestDirName = "manifests"
	manifestPrefix  = "manifest-"
	manifestSuffix  = ".json"
	currentName     = "CURRENT"

	dataPrefix = "seg-"
	dataSuffix = ".data"
	tmpSuffix  = ".tmp"
)

// SegmentEntry describes one data segment tracked by a manifest.
type SegmentEntry struct {
	ID   string `json:"id"`
	Name string `json:"name"`
	Size int64  `json:"size"`
	CRC  uint32 `json:"crc"`
}

// Manifest is one immutable, versioned view of the live segment set.
// Versions are monotonically increasing; every successful create or evict
// produces a new version.
type Manifest struct {
	Version  uint64         `json:"version"`
	Segments []SegmentEntry `json:"segments"`

	// CRC protects payload against torn writes. It is populated on encode
	// and verified on decode.
	CRC uint32 `json:"crc"`
}

type manifestWire struct {
	Version  uint64         `json:"version"`
	Segments []SegmentEntry `json:"segments"`
}

func (m *Manifest) segmentByName() map[string]SegmentEntry {
	out := make(map[string]SegmentEntry, len(m.Segments))
	for _, e := range m.Segments {
		out[e.Name] = e
	}
	return out
}

// Lookup returns the entry for a data file name and whether it is present.
func (m *Manifest) Lookup(name string) (SegmentEntry, bool) {
	for _, e := range m.Segments {
		if e.Name == name {
			return e, true
		}
	}
	return SegmentEntry{}, false
}

func encodeManifest(m *Manifest) ([]byte, error) {
	wire := manifestWire{Version: m.Version, Segments: m.Segments}
	payload, err := json.Marshal(&wire)
	if err != nil {
		return nil, err
	}
	out := &Manifest{Version: m.Version, Segments: m.Segments, CRC: crc32.ChecksumIEEE(payload)}
	return json.MarshalIndent(out, "", "  ")
}

func decodeManifest(raw []byte) (*Manifest, error) {
	m := &Manifest{}
	if err := json.Unmarshal(raw, m); err != nil {
		return nil, fmt.Errorf("manifest parse: %w", err)
	}
	var wire manifestWire
	if err := json.Unmarshal(raw, &wire); err != nil {
		return nil, err
	}
	if crc32.ChecksumIEEE(marshalForCRC(wire)) != m.CRC {
		return nil, fmt.Errorf("manifest crc mismatch (torn write)")
	}
	m.Segments = wire.Segments
	m.Version = wire.Version
	return m, nil
}

func marshalForCRC(wire manifestWire) []byte {
	// CRC is computed over the canonical JSON form of the versioned
	// payload; marshal errors cannot occur for this fixed struct.
	b, err := json.Marshal(&wire)
	if err != nil {
		panic(err)
	}
	return b
}

func manifestName(version uint64) string {
	return fmt.Sprintf("%s%020d%s", manifestPrefix, version, manifestSuffix)
}

func parseManifestVersion(name string) (uint64, bool) {
	if !strings.HasPrefix(name, manifestPrefix) || !strings.HasSuffix(name, manifestSuffix) {
		return 0, false
	}
	mid := name[len(manifestPrefix) : len(name)-len(manifestSuffix)]
	v, err := strconv.ParseUint(mid, 10, 64)
	if err != nil {
		return 0, false
	}
	return v, true
}

// listManifests returns versioned manifest files sorted by version.
func listManifests(dir string) ([]string, error) {
	entries, err := os.ReadDir(dir)
	if err != nil {
		return nil, err
	}
	var names []string
	for _, e := range entries {
		if e.IsDir() {
			continue
		}
		if _, ok := parseManifestVersion(e.Name()); ok {
			names = append(names, e.Name())
		}
	}
	sort.Slice(names, func(i, j int) bool {
		vi, _ := parseManifestVersion(names[i])
		vj, _ := parseManifestVersion(names[j])
		return vi < vj
	})
	return names, nil
}

func readManifestFile(path string) (*Manifest, error) {
	raw, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	return decodeManifest(raw)
}

// loadManifest selects the effective manifest: the CURRENT target when it
// is readable and valid; otherwise the highest valid versioned manifest.
// It returns the manifest, the directory listing of versioned files and
// whether CURRENT was usable.
func loadManifest(dir string) (*Manifest, []string, error) {
	names, err := listManifests(dir)
	if err != nil {
		return nil, nil, err
	}
	currentPath := filepath.Join(dir, currentName)
	if raw, err := os.ReadFile(currentPath); err == nil {
		target := strings.TrimSpace(string(raw))
		if target != "" && filepath.Base(target) == target {
			if m, err := readManifestFile(filepath.Join(dir, target)); err == nil {
				return m, names, nil
			}
		}
	}
	for i := len(names) - 1; i >= 0; i-- {
		if m, err := readManifestFile(filepath.Join(dir, names[i])); err == nil {
			return m, names, nil
		}
	}
	if len(names) == 0 {
		return &Manifest{Version: 0, Segments: nil}, names, nil
	}
	return nil, names, fmt.Errorf("no valid manifest recoverable in %s", dir)
}

// manifestCommit persists a new manifest version and updates CURRENT
// atomically. Old version files beyond retainVersions are pruned after the
// new CURRENT is durable; pruning never removes the file CURRENT points at.
type manifestCommitParams struct {
	dir            string
	manifest       *Manifest
	retainVersions int
	hooks          FaultHooks
}

func commitManifest(p manifestCommitParams) error {
	data, err := encodeManifest(p.manifest)
	if err != nil {
		return err
	}
	versionName := manifestName(p.manifest.Version)
	if err := writeAtomic(p.dir, versionName, data, p.hooks.manifestHook(p.manifest.Version)); err != nil {
		return err
	}
	if err := writeAtomic(p.dir, currentName, []byte(versionName+"\n"), p.hooks.currentHook(p.manifest.Version)); err != nil {
		return err
	}
	return pruneManifests(p.dir, versionName, p.retainVersions)
}

func pruneManifests(dir, keepName string, retainVersions int) error {
	if retainVersions <= 0 {
		return nil
	}
	names, err := listManifests(dir)
	if err != nil {
		return err
	}
	if len(names) <= retainVersions {
		return nil
	}
	// Keep the highest retainVersions files, always including keepName.
	cut := len(names) - retainVersions
	var firstErr error
	for _, name := range names[:cut] {
		if name == keepName {
			continue
		}
		if err := os.Remove(filepath.Join(dir, name)); err != nil && firstErr == nil {
			firstErr = err
		}
	}
	if err := fsyncDir(dir); err != nil && firstErr == nil {
		firstErr = err
	}
	return firstErr
}

// removeTempFiles deletes every leftover temp file in dir and returns the
// number removed. Only files whose names carry a temp marker are touched.
func removeTempFiles(dir string) (int, error) {
	entries, err := os.ReadDir(dir)
	if err != nil {
		return 0, err
	}
	removed := 0
	var firstErr error
	for _, e := range entries {
		if e.IsDir() {
			continue
		}
		if strings.Contains(e.Name(), tmpSuffix) {
			if err := os.Remove(filepath.Join(dir, e.Name())); err != nil && !os.IsNotExist(err) && firstErr == nil {
				firstErr = err
			} else {
				removed++
			}
		}
	}
	if err := fsyncDir(dir); err != nil && firstErr == nil {
		firstErr = err
	}
	return removed, firstErr
}
