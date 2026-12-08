package faultyvfs

import (
	"encoding/binary"
	"fmt"
	"hash/crc32"
)

// Log frame layout (little endian):
//
//	magic(4)=FLG1 | payloadLen(4) | seq(8) | payload | crc32(4)
//
// crc32 is computed over magic|len|seq|payload. A trailing partial or
// checksum-mismatched frame is a torn tail: legal after a crash, but it must
// be the last frame of the log.
const (
	logMagic  = uint32(0x464c4731) // "FLG1"
	logHeader = 4 + 4 + 8
	logFooter = 4
)

// LogRecord is one decoded WAL record.
type LogRecord struct {
	Seq     uint64
	Payload []byte
}

// EncodeLogFrame serializes a record into a self-checking frame.
func EncodeLogFrame(seq uint64, payload []byte) []byte {
	buf := make([]byte, logHeader+len(payload)+logFooter)
	binary.LittleEndian.PutUint32(buf[0:4], logMagic)
	binary.LittleEndian.PutUint32(buf[4:8], uint32(len(payload)))
	binary.LittleEndian.PutUint64(buf[8:16], seq)
	copy(buf[16:], payload)
	csum := crc32.ChecksumIEEE(buf[:logHeader+len(payload)])
	binary.LittleEndian.PutUint32(buf[len(buf)-4:], csum)
	return buf
}

// ViolationKind categorizes an invariant failure.
type ViolationKind string

const (
	ViolationLogTorn          ViolationKind = "log-torn-frame"
	ViolationLogHole          ViolationKind = "log-sequence-hole"
	ViolationLogChecksum      ViolationKind = "log-checksum"
	ViolationLogGarbage       ViolationKind = "log-garbage"
	ViolationDurability       ViolationKind = "durability-gap"
	ViolationTableMissing     ViolationKind = "table-missing"
	ViolationTableOrder       ViolationKind = "table-key-order"
	ViolationTableChecksum    ViolationKind = "table-checksum"
	ViolationTableFrame       ViolationKind = "table-frame"
	ViolationManifestDangling ViolationKind = "manifest-dangling"
)

// Violation is one failed invariant with enough detail to locate its cause.
type Violation struct {
	Kind   ViolationKind
	Path   string
	Detail string
	Seq    int64
	Offset int64
}

func (v Violation) Error() string {
	return fmt.Sprintf("%s at %s: %s", v.Kind, v.Path, v.Detail)
}

// LogModel validates a crash image's WAL against frame and ordering rules.
type LogModel struct {
	// RequireContiguous rejects holes in frame sequence numbers.
	RequireContiguous bool
	// StartSeq is the expected first sequence when RequireContiguous is set.
	StartSeq uint64
	// Acked is the number of records the application considered durable.
	// When positive, every image must contain at least Acked valid records.
	Acked int
}

// ParseLog decodes all frames. A torn tail returns the valid prefix plus a
// single ViolationLogTorn violation rather than failing outright.
func ParseLog(data []byte) ([]LogRecord, []Violation) {
	var records []LogRecord
	var violations []Violation
	off := 0
	for off < len(data) {
		if len(data)-off < logHeader {
			violations = append(violations, Violation{
				Kind: ViolationLogTorn, Offset: int64(off),
				Detail: "partial frame header",
			})
			return records, violations
		}
		magic := binary.LittleEndian.Uint32(data[off : off+4])
		if magic != logMagic {
			violations = append(violations, Violation{
				Kind: ViolationLogGarbage, Offset: int64(off),
				Detail: "bad magic; non-log bytes in frame slot",
			})
			return records, violations
		}
		payloadLen := int(binary.LittleEndian.Uint32(data[off+4 : off+8]))
		frameLen := logHeader + payloadLen + logFooter
		if payloadLen < 0 || len(data)-off < frameLen {
			violations = append(violations, Violation{
				Kind: ViolationLogTorn, Offset: int64(off),
				Detail: fmt.Sprintf("frame declares %d payload bytes but file ends", payloadLen),
			})
			return records, violations
		}
		body := data[off : off+logHeader+payloadLen]
		want := crc32.ChecksumIEEE(body)
		got := binary.LittleEndian.Uint32(data[off+logHeader+payloadLen : off+frameLen])
		if want != got {
			violations = append(violations, Violation{
				Kind: ViolationLogChecksum, Offset: int64(off),
				Detail: "frame checksum mismatch (torn or reordered write)",
			})
			return records, violations
		}
		seq := binary.LittleEndian.Uint64(data[off+8 : off+16])
		payload := make([]byte, payloadLen)
		copy(payload, data[off+logHeader:off+logHeader+payloadLen])
		records = append(records, LogRecord{Seq: seq, Payload: payload})
		off += frameLen
	}
	return records, violations
}

// Check validates the file at logPath inside one crash image.
func (m LogModel) Check(img *CrashImage, logPath string) ([]LogRecord, []Violation) {
	logPath = cleanPath(logPath)
	data := img.Read(logPath)
	if data == nil {
		return nil, []Violation{{
			Kind: ViolationLogTorn, Path: logPath,
			Detail: "log file absent: directory entry or create was not synced",
		}}
	}
	records, violations := ParseLog(data)
	for i := range violations {
		violations[i].Path = logPath
	}
	if m.RequireContiguous {
		want := m.StartSeq
		for _, rec := range records {
			if rec.Seq != want {
				violations = append(violations, Violation{
					Kind: ViolationLogHole, Path: logPath, Seq: int64(rec.Seq),
					Detail: fmt.Sprintf("expected seq %d, found %d", want, rec.Seq),
				})
				break
			}
			want++
		}
	}
	if m.Acked > 0 && len(records) < m.Acked {
		violations = append(violations, Violation{
			Kind: ViolationDurability, Path: logPath,
			Detail: fmt.Sprintf("application acknowledged %d records but image holds %d valid frames", m.Acked, len(records)),
		})
	}
	return records, violations
}

// CheckAll runs Check across every image and returns grouped violations.
func (m LogModel) CheckAll(report *CrashReport, logPath string) map[int][]Violation {
	out := make(map[int][]Violation, len(report.Images))
	for i, img := range report.Images {
		if _, violations := m.Check(img, logPath); len(violations) > 0 {
			out[i] = violations
		}
	}
	return out
}
