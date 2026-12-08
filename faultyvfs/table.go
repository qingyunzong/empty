package faultyvfs

import (
	"bytes"
	"encoding/binary"
	"fmt"
	"hash/crc32"
)

// Table frame layout (little endian):
//
//	klen(4) | vlen(4) | key | value | crc32(4)
//
// An ordered table is valid only if every frame checksums and keys are
// strictly ascending. Because the file is published atomically through a
// rename, a torn frame anywhere (not merely at the tail) is a corruption:
// it means the rename or the data sync barrier was missing.
const tableFooter = 4

// KV is one ordered-table entry.
type KV struct {
	Key   []byte
	Value []byte
}

// EncodeTable serializes an ordered KV list. Keys must already be ascending.
func EncodeTable(entries []KV) []byte {
	size := 0
	for _, e := range entries {
		size += 8 + len(e.Key) + len(e.Value) + tableFooter
	}
	buf := make([]byte, 0, size)
	tmp := make([]byte, 8)
	for _, e := range entries {
		binary.LittleEndian.PutUint32(tmp, uint32(len(e.Key)))
		buf = append(buf, tmp[:4]...)
		binary.LittleEndian.PutUint32(tmp, uint32(len(e.Value)))
		buf = append(buf, tmp[:4]...)
		bodyStart := len(buf)
		buf = append(buf, e.Key...)
		buf = append(buf, e.Value...)
		csum := crc32.ChecksumIEEE(buf[bodyStart-len(tmp):])
		buf = binary.LittleEndian.AppendUint32(buf, csum)
	}
	return buf
}

// ParseTable decodes a table, stopping at the first corrupt frame.
func ParseTable(data []byte) ([]KV, []Violation) {
	var entries []KV
	off := 0
	for off < len(data) {
		if len(data)-off < 8 {
			return entries, []Violation{{
				Kind: ViolationTableFrame, Offset: int64(off),
				Detail: "truncated frame header (torn table write)",
			}}
		}
		keyLen := int(binary.LittleEndian.Uint32(data[off : off+4]))
		valLen := int(binary.LittleEndian.Uint32(data[off+4 : off+8]))
		frameLen := 8 + keyLen + valLen + tableFooter
		if keyLen < 0 || valLen < 0 || len(data)-off < frameLen {
			return entries, []Violation{{
				Kind: ViolationTableFrame, Offset: int64(off),
				Detail: "frame length exceeds file: torn table write",
			}}
		}
		bodyEnd := off + 8 + keyLen + valLen
		want := crc32.ChecksumIEEE(data[off:bodyEnd])
		got := binary.LittleEndian.Uint32(data[bodyEnd : bodyEnd+tableFooter])
		if want != got {
			return entries, []Violation{{
				Kind: ViolationTableChecksum, Offset: int64(off),
				Detail: "entry checksum mismatch",
			}}
		}
		key := cloneBytes(data[off+8 : off+8+keyLen])
		val := cloneBytes(data[off+8+keyLen : bodyEnd])
		entries = append(entries, KV{Key: key, Value: val})
		off = bodyEnd + tableFooter
	}
	return entries, nil
}

// TableModel validates one ordered table inside a crash image.
type TableModel struct {
	// RequireEntries asserts the table contains at least this many entries,
	// e.g. the number of entries written before the crash fault point.
	RequireEntries int
	// ExpectKeys, when non-nil, requires an exact key sequence.
	ExpectKeys [][]byte
}

// Check validates the table at tablePath.
func (m TableModel) Check(img *CrashImage, tablePath string) ([]KV, []Violation) {
	tablePath = cleanPath(tablePath)
	data := img.Read(tablePath)
	if data == nil {
		return nil, []Violation{{
			Kind: ViolationTableMissing, Path: tablePath,
			Detail: "table absent: temp-file rename or parent dir sync lost",
		}}
	}
	entries, violations := ParseTable(data)
	for i := range violations {
		violations[i].Path = tablePath
	}
	for i := 1; i < len(entries); i++ {
		if bytes.Compare(entries[i-1].Key, entries[i].Key) >= 0 {
			violations = append(violations, Violation{
				Kind: ViolationTableOrder, Path: tablePath,
				Detail: fmt.Sprintf("keys not strictly ascending at entry %d", i),
			})
			break
		}
	}
	if m.RequireEntries > 0 && len(entries) < m.RequireEntries {
		violations = append(violations, Violation{
			Kind: ViolationTableFrame, Path: tablePath,
			Detail: fmt.Sprintf("table has %d intact entries, require %d", len(entries), m.RequireEntries),
		})
	}
	if m.ExpectKeys != nil {
		if len(entries) != len(m.ExpectKeys) {
			violations = append(violations, Violation{
				Kind: ViolationTableFrame, Path: tablePath,
				Detail: fmt.Sprintf("entry count %d != expected %d", len(entries), len(m.ExpectKeys)),
			})
		} else {
			for i, want := range m.ExpectKeys {
				if !bytes.Equal(entries[i].Key, want) {
					violations = append(violations, Violation{
						Kind: ViolationTableOrder, Path: tablePath,
						Detail: fmt.Sprintf("entry %d key mismatch", i),
					})
					break
				}
			}
		}
	}
	return entries, violations
}

// CheckAll runs Check across every image.
func (m TableModel) CheckAll(report *CrashReport, tablePath string) map[int][]Violation {
	out := make(map[int][]Violation, len(report.Images))
	for i, img := range report.Images {
		if _, violations := m.Check(img, tablePath); len(violations) > 0 {
			out[i] = violations
		}
	}
	return out
}

// ManifestModel validates a WAL-style manifest whose payloads name table
// files, enforcing the cross-file invariant that every referenced table must
// exist and be internally valid in the same image.
type ManifestModel struct {
	ManifestPath string
	Tables       []TableModel // keyed by order; paths come from manifest payloads
}

// Check validates manifest plus every referenced table in one image.
func (mm ManifestModel) Check(img *CrashImage) []Violation {
	logModel := LogModel{RequireContiguous: true}
	records, violations := logModel.Check(img, mm.ManifestPath)
	for _, rec := range records {
		tablePath := string(rec.Payload)
		if !img.Exists(tablePath) {
			violations = append(violations, Violation{
				Kind: ViolationManifestDangling, Path: tablePath,
				Detail: "manifest references table missing from image",
			})
			continue
		}
		_, tableViolations := TableModel{}.Check(img, tablePath)
		violations = append(violations, tableViolations...)
	}
	return violations
}

// CheckAll runs Check across every image.
func (mm ManifestModel) CheckAll(report *CrashReport) map[int][]Violation {
	out := make(map[int][]Violation, len(report.Images))
	for i, img := range report.Images {
		if violations := mm.Check(img); len(violations) > 0 {
			out[i] = violations
		}
	}
	return out
}
