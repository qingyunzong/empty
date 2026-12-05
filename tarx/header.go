package tarx

import "time"

// Header is the portable, decoded representation of a tar member.
//
// For ordinary members Size is the logical data length. For sparse members
// Sparse.RealSize is the reconstructed disk-image length; Size is also set to
// that logical length by Reader. The physical USTAR payload size is available
// on Entry.PhysicalSize.
type Header struct {
	Name       string
	LinkName   string
	Mode       int64
	UID        int
	GID        int
	UserName   string
	GroupName  string
	Size       int64
	ModTime    time.Time
	AccessTime time.Time
	ChangeTime time.Time
	Typeflag   TypeFlag
	DevMajor   int64
	DevMinor   int64

	// Xattrs contains SCHILY.xattr.* values keyed by the xattr name without
	// the "SCHILY.xattr." prefix.
	Xattrs map[string]string

	// PAX contains additional explicit PAX records emitted for this entry.
	// Standard fields such as path and mtime are generated automatically.
	PAX map[string]string

	// Sparse configures WriteSparseEntry. When Segments is nil the source is
	// scanned in blocks. Reader populates Entry.Sparse with the decoded map.
	Sparse *SparseInfo
}

// SparseInfo describes PAX Sparse 1.0 packaging parameters.
type SparseInfo struct {
	Major         int
	Minor         int
	RealSize      int64
	Segments      []Segment
	ScanBlockSize int64
}

func cloneStringMap(in map[string]string) map[string]string {
	if len(in) == 0 {
		return map[string]string{}
	}
	out := make(map[string]string, len(in))
	for key, value := range in {
		out[key] = value
	}
	return out
}
