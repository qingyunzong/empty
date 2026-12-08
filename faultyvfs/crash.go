package faultyvfs

import "math/rand/v2"

// CrashMode names a legal weak-ordering crash shape.
type CrashMode string

const (
	// ModeClean: only data and directory entries that passed a sync survive.
	ModeClean CrashMode = "clean"
	// ModeFull: every buffered write and pending entry survives.
	ModeFull CrashMode = "full"
	// ModeReorder: dirty blocks persist in arbitrary order, independently.
	ModeReorder CrashMode = "reorder"
	// ModeTorn: one sector of one dirty block is a half-written tear.
	ModeTorn CrashMode = "torn"
	// ModeTornOld: torn sector whose unwritten half keeps old bytes.
	ModeTornOld CrashMode = "torn-old"
	// ModeRandom: randomized combination of the above, driven by seed.
	ModeRandom CrashMode = "random"
)

// Fate describes how a single block ended up in a crash image.
type Fate string

const (
	FateDurable    Fate = "durable"     // last fsync'ed contents
	FateNewest     Fate = "newest"      // newest dirty version fully persisted
	FateOldVersion Fate = "old-version" // an earlier dirty version: reorder
	FateTorn       Fate = "torn"        // sector partially written, rest zero
	FateTornOld    Fate = "torn-old"    // sector partially written, rest old
	FateDropped    Fate = "dropped"     // write lost, block absent/zero
)

// BlockFate records the provenance of one block in a crash image.
type BlockFate struct {
	Index      uint64
	Fate       Fate
	VersionSeq int64 // seq of the selected write version, 0 when durable
	TornSector int   // -1 unless the block is torn
}

// DirFate records how one directory entry mutation resolved.
type DirFate struct {
	Dir       string
	Applied   bool
	Operation OpKind
	Name      string
	NewName   string
	Seq       int64
}

// CrashImage is one legal on-disk state after a power loss at a fault point.
type CrashImage struct {
	Mode       CrashMode
	Seed       int64
	Files      map[string][]byte // path -> reconstructed bytes
	fileView   map[string]*fileView
	FileBlocks map[string][]BlockFate
	DirEntries map[string][]string // dir path -> surviving entry names
	DirFates   []DirFate
	Lengths    map[string]int64
}

// fileView is the sparse block representation of a crashed file. Blocks are
// shared with live VFS buffers; Read copies only the requested window, so a
// crash generation never copies an entire file unless a consumer asks for it.
type fileView struct {
	block  int
	length int64
	blocks [][]byte
	index  []uint64
}

func (fv *fileView) readAt(p []byte, off int64) int {
	n := 0
	block := int64(fv.block)
	for n < len(p) && off+int64(n) < fv.length {
		pos := off + int64(n)
		idx := pos / block
		lo, hi := 0, len(fv.index)
		for lo < hi {
			mid := (lo + hi) / 2
			if fv.index[mid] < uint64(idx) {
				lo = mid + 1
			} else {
				hi = mid
			}
		}
		start := pos % block
		take := int(block - start)
		if take > len(p)-n {
			take = len(p) - n
		}
		if int64(take) > fv.length-pos {
			take = int(fv.length - pos)
		}
		if lo < len(fv.index) && fv.index[lo] == uint64(idx) && fv.blocks[lo] != nil {
			copy(p[n:n+take], fv.blocks[lo][start:start+int64(take)])
		}
		n += take
	}
	return n
}

func (fv *fileView) bytes() []byte {
	out := make([]byte, fv.length)
	for i, data := range fv.blocks {
		if data == nil {
			continue
		}
		start := int64(fv.index[i]) * int64(fv.block)
		if start >= fv.length {
			continue
		}
		n := int64(fv.block)
		if start+n > fv.length {
			n = fv.length - start
		}
		copy(out[start:start+n], data[:n])
	}
	return out
}

// Exists reports whether a path is reachable in the image.
func (img *CrashImage) Exists(p string) bool {
	p = cleanPath(p)
	if _, ok := img.Files[p]; ok {
		return true
	}
	if _, ok := img.fileView[p]; ok {
		return true
	}
	if _, ok := img.DirEntries[p]; ok {
		return true
	}
	return false
}

// Read returns the reconstructed bytes of a regular file, or nil if absent.
// The first call materializes the shared sparse blocks into a contiguous copy.
func (img *CrashImage) Read(p string) []byte {
	p = cleanPath(p)
	if data, ok := img.Files[p]; ok {
		return data
	}
	if fv, ok := img.fileView[p]; ok {
		data := fv.bytes()
		img.Files[p] = data
		return data
	}
	return nil
}

// ReadAt reads crashed file bytes at off without materializing the whole file.
func (img *CrashImage) ReadAt(p string, dst []byte, off int64) int {
	if fv, ok := img.fileView[cleanPath(p)]; ok {
		return fv.readAt(dst, off)
	}
	data := img.Read(p)
	if off >= int64(len(data)) {
		return 0
	}
	return copy(dst, data[off:])
}

// Size returns the post-crash file length and whether the file exists.
func (img *CrashImage) Size(p string) (int64, bool) {
	n, ok := img.Lengths[cleanPath(p)]
	return n, ok
}

// CrashOptions controls crash image generation.
type CrashOptions struct {
	// ExtraRandom is the number of additional randomized images to produce.
	ExtraRandom int
	// Seed seeds deterministic image generation.
	Seed int64
}

// CrashReport bundles all legal images at a fault point plus the unsynced
// operations that explain them.
type CrashReport struct {
	Seed     int64
	Images   []*CrashImage
	Unsynced []OpRecord
	Handles  []HandleInfo
}

// Crash materializes every standard legal crash image plus ExtraRandom
// randomized ones. It never mutates live VFS state.
func (v *VFS) Crash(opts CrashOptions) *CrashReport {
	v.mu.RLock()
	unsynced := make([]OpRecord, 0)
	for _, op := range v.journal {
		if !v.isDurableLocked(op) {
			unsynced = append(unsynced, op)
		}
	}
	handles := make([]HandleInfo, 0, len(v.handles))
	for f := range v.handles {
		handles = append(handles, HandleInfo{Inode: f.inode, Path: f.path, Flags: f.flags, Offset: f.offset})
	}

	modes := []CrashMode{ModeClean, ModeFull, ModeReorder, ModeTorn, ModeTornOld}
	report := &CrashReport{Seed: opts.Seed, Handles: handles, Unsynced: unsynced}
	report.Images = make([]*CrashImage, 0, len(modes)+opts.ExtraRandom)
	plan := v.makePlan()
	for i, mode := range modes {
		rng := rand.New(rand.NewPCG(uint64(opts.Seed), uint64(i+1)))
		report.Images = append(report.Images, v.build(mode, opts.Seed+int64(i+1), rng, plan))
	}
	for i := 0; i < opts.ExtraRandom; i++ {
		seed := opts.Seed + 1000 + int64(i)
		rng := rand.New(rand.NewPCG(uint64(seed), uint64(i)+77))
		report.Images = append(report.Images, v.build(ModeRandom, seed, rng, plan))
	}
	v.mu.RUnlock()
	return report
}

// isDurableLocked reports whether an operation is covered by a later sync
// barrier of the right kind (file sync for data, dir sync for entries).
func (v *VFS) isDurableLocked(op OpRecord) bool {
	switch op.Kind {
	case OpWrite, OpTruncate:
		if in, ok := v.inodes[op.Inode]; ok && in.fileSyncSeq >= op.Seq {
			return true
		}
		return false
	case OpCreate, OpMkdir, OpRename, OpRemove:
		if ds, ok := v.dirs[op.Dir]; ok && ds.syncSeq >= op.Seq {
			return true
		}
		return false
	default:
		return true
	}
}

// Locate returns the unsynced journal operations touching path. The returned
// records point directly at the missing fsync/SyncDir barriers.
func (r *CrashReport) Locate(path string) []OpRecord {
	path = cleanPath(path)
	out := make([]OpRecord, 0)
	for _, op := range r.Unsynced {
		if op.Path == path || op.NewPath == path || op.Dir == path {
			out = append(out, op)
		}
	}
	return out
}
