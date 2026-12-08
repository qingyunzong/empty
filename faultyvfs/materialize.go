package faultyvfs

import (
	"math/rand/v2"
	"sort"
)

// dirMaterialization resolves the durable entry set of one directory.
// clean/full are deterministic; randomized modes decide each pending meta op
// independently, modelling an unsynchronized directory whose metadata writes
// can land in any subset or order.
func materializeDir(ds *dirState, dirPath string, mode CrashMode, rng *rand.Rand) (map[string]dentry, []DirFate) {
	entries := make(map[string]dentry, len(ds.dur)+len(ds.pending))
	for k, de := range ds.dur {
		entries[k] = de
	}
	fates := make([]DirFate, 0, len(ds.pending))
	for _, op := range ds.pending {
		kind := opKindOfMeta(op.kind)
		apply := false
		switch mode {
		case ModeClean:
			apply = false
		case ModeFull:
			apply = true
		default:
			apply = rng.IntN(2) == 1
		}
		fates = append(fates, DirFate{
			Dir: dirPath, Applied: apply, Operation: kind,
			Name: op.name, NewName: op.newName, Seq: op.seq,
		})
		if !apply {
			continue
		}
		switch op.kind {
		case mCreate:
			entries[op.name] = op.ref
		case mRemove:
			delete(entries, op.name)
		case mRename:
			// Same-directory renames do not carry a ref; the moved entry is
			// the one currently under the new name. Cross-directory renames
			// carry it explicitly.
			de := op.ref
			if de.inode == 0 {
				de = ds.cur[op.newName]
			}
			delete(entries, op.name)
			if de.inode != 0 {
				entries[op.newName] = de
			}
		}
	}
	return entries, fates
}

func opKindOfMeta(k metaKind) OpKind {
	switch k {
	case mCreate:
		return OpCreate
	case mRemove:
		return OpRemove
	case mRename:
		return OpRename
	default:
		return OpUnknown
	}
}

// build constructs one complete crash image from live VFS state. It must run
// while the VFS read lock is held so no mutation can change the maps.
func (v *VFS) build(mode CrashMode, seed int64, rng *rand.Rand, plan *crashPlan) *CrashImage {
	img := &CrashImage{
		Mode:       mode,
		Seed:       seed,
		Files:      make(map[string][]byte, plan.fileCount),
		fileView:   make(map[string]*fileView, plan.fileCount),
		FileBlocks: make(map[string][]BlockFate, plan.fileCount),
		DirEntries: make(map[string][]string, len(v.dirs)),
		Lengths:    make(map[string]int64, plan.fileCount),
	}
	img.DirFates = make([]DirFate, 0, plan.pendingCount)

	entrySets := make(map[string]map[string]dentry, len(v.dirs))
	for dirPath, ds := range v.dirs {
		entries, fates := materializeDir(ds, dirPath, mode, rng)
		entrySets[dirPath] = entries
		img.DirFates = append(img.DirFates, fates...)
		// List the actual surviving entries, not the pre-crash names: a
		// crash may legitimately drop entries from this directory.
		names := make([]string, 0, len(entries))
		for name := range entries {
			names = append(names, name)
		}
		sort.Strings(names)
		img.DirEntries[dirPath] = names
	}

	type link struct {
		path string
		de   dentry
	}
	queue := make([]link, 0, len(entrySets["/"]))
	for name, de := range entrySets["/"] {
		queue = append(queue, link{path: "/" + name, de: de})
	}
	reachable := map[uint64]string{}
	for len(queue) > 0 {
		cur := queue[0]
		queue = queue[1:]
		if _, seen := reachable[cur.de.inode]; seen {
			continue
		}
		reachable[cur.de.inode] = cur.path
		if cur.de.dir {
			for name, de := range entrySets[cur.path] {
				queue = append(queue, link{path: cur.path + "/" + name, de: de})
			}
		}
	}

	for _, id := range plan.sortedInodes {
		p, ok := reachable[id]
		if !ok {
			continue
		}
		in := v.inodes[id]
		if in == nil || in.dir {
			continue
		}
		fv, fates, length := v.materializeFile(in, mode, rng, plan.blocks[id])
		img.fileView[p] = fv
		img.FileBlocks[p] = fates
		img.Lengths[p] = length
	}
	return img
}

// crashPlan caches ordering that is identical for every image produced at a
// fault point, so individual image builds skip all sorting and map key scans.
type crashPlan struct {
	sortedInodes []uint64
	blocks       map[uint64][]uint64
	fileCount    int
	pendingCount int
}

func (v *VFS) makePlan() *crashPlan {
	plan := &crashPlan{
		sortedInodes: make([]uint64, 0, len(v.inodes)),
		blocks:       make(map[uint64][]uint64, len(v.inodes)),
	}
	for id := range v.inodes {
		plan.sortedInodes = append(plan.sortedInodes, id)
	}
	sort.Slice(plan.sortedInodes, func(i, j int) bool { return plan.sortedInodes[i] < plan.sortedInodes[j] })
	for id, in := range v.inodes {
		if !in.dir {
			plan.fileCount++
		}
		idxSet := make(map[uint64]struct{}, len(in.dur)+len(in.dirty))
		for idx := range in.dur {
			idxSet[idx] = struct{}{}
		}
		for idx := range in.dirty {
			idxSet[idx] = struct{}{}
		}
		indexes := make([]uint64, 0, len(idxSet))
		for idx := range idxSet {
			indexes = append(indexes, idx)
		}
		sort.Slice(indexes, func(i, j int) bool { return indexes[i] < indexes[j] })
		plan.blocks[id] = indexes
	}
	for _, ds := range v.dirs {
		plan.pendingCount += len(ds.pending)
	}
	return plan
}

// materializeFile reconstructs one file's bytes and block provenance. Block
// slices are shared with live state unless a tear or length trim changes
// them, keeping the common case allocation free.
func (v *VFS) materializeFile(in *inode, mode CrashMode, rng *rand.Rand, indexes []uint64) (*fileView, []BlockFate, int64) {
	block := int64(v.block)
	fates := make([]BlockFate, 0, len(indexes))
	chosen := make([][]byte, len(indexes))
	maxEnd := int64(0)

	tornIdx := uint64(0)
	hasTorn := mode == ModeTorn || mode == ModeTornOld
	if hasTorn {
		dirtyIdx := planDirtyIndexes(in, indexes)
		if len(dirtyIdx) == 0 {
			hasTorn = false
		} else {
			tornIdx = dirtyIdx[rng.IntN(len(dirtyIdx))]
		}
	}

	for pos, idx := range indexes {
		var versions []blockVersion
		for _, ver := range in.dirty[idx] {
			if ver.seq > in.syncedSeq {
				versions = append(versions, ver)
			}
		}
		durable := in.dur[idx]
		bf := BlockFate{Index: idx, TornSector: -1}
		var data []byte

		switch {
		case hasTorn && idx == tornIdx:
			latest := versions[len(versions)-1]
			sectorCount := int(block) / v.sector
			// A torn write always leaves at least the final sector
			// unwritten, so the tear boundary never covers the whole block.
			sec := 0
			if sectorCount > 1 {
				sec = rng.IntN(sectorCount - 1)
			}
			torn := make([]byte, block)
			prefix := int64(v.sector) * int64(sec+1)
			if mode == ModeTornOld && durable != nil {
				copy(torn, durable)
			}
			copy(torn[:prefix], latest.data[:prefix])
			if mode == ModeTorn {
				bf.Fate = FateTorn
			} else {
				bf.Fate = FateTornOld
			}
			bf.VersionSeq = latest.seq
			bf.TornSector = sec
			data = torn
		case len(versions) == 0:
			bf.Fate = FateDurable
			data = durable
		default:
			data, bf = chooseBlock(idx, versions, durable, mode, rng)
		}

		if data != nil {
			chosen[pos] = data
			if end := int64(idx+1) * block; end > maxEnd {
				maxEnd = end
			}
		} else {
			bf.Fate = FateDropped
		}
		fates = append(fates, bf)
	}

	length := pickLength(in, mode, rng, maxEnd)
	if length > maxEnd {
		length = maxEnd
	}
	fv := &fileView{
		block:  v.block,
		length: length,
		blocks: chosen,
		index:  indexes,
	}
	return fv, fates, length
}

func chooseBlock(idx uint64, versions []blockVersion, durable []byte, mode CrashMode, rng *rand.Rand) ([]byte, BlockFate) {
	latest := versions[len(versions)-1]
	bf := BlockFate{Index: idx, TornSector: -1}
	switch mode {
	case ModeClean:
		if durable != nil {
			bf.Fate = FateDurable
			return durable, bf
		}
		bf.Fate = FateDropped
		return nil, bf
	case ModeFull:
		bf.Fate = FateNewest
		bf.VersionSeq = latest.seq
		return latest.data, bf
	default:
		switch rng.IntN(4) {
		case 0:
			if durable != nil {
				bf.Fate = FateDurable
				return durable, bf
			}
			bf.Fate = FateDropped
			return nil, bf
		case 1:
			bf.Fate = FateDropped
			return nil, bf
		case 2:
			pick := versions[rng.IntN(len(versions))]
			bf.Fate = FateOldVersion
			bf.VersionSeq = pick.seq
			return pick.data, bf
		default:
			bf.Fate = FateNewest
			bf.VersionSeq = latest.seq
			return latest.data, bf
		}
	}
}

func pickLength(in *inode, mode CrashMode, rng *rand.Rand, blockEnd int64) int64 {
	switch mode {
	case ModeClean:
		return in.durLen
	case ModeFull:
		return in.curLen
	default:
		if rng.IntN(2) == 0 && in.durLen > 0 {
			return in.durLen
		}
		return in.curLen
	}
}

// planDirtyIndexes returns, in ascending order, the blocks that hold writes
// newer than the last file-sync barrier.
func planDirtyIndexes(in *inode, indexes []uint64) []uint64 {
	dirtyIdx := make([]uint64, 0)
	for _, idx := range indexes {
		for _, ver := range in.dirty[idx] {
			if ver.seq > in.syncedSeq {
				dirtyIdx = append(dirtyIdx, idx)
				break
			}
		}
	}
	return dirtyIdx
}
