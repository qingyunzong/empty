package faultyvfs

import "sort"

// Rename renames (moves) a directory entry. For a cross-directory move the
// rename is recorded as a pending meta op on both parent directories, so a
// crash may leave the entry at the source, at the destination, or in limbo.
func (v *VFS) Rename(oldPath, newPath string) error {
	oldPath = cleanPath(oldPath)
	newPath = cleanPath(newPath)
	v.mu.Lock()
	defer v.mu.Unlock()
	if oldPath == "/" || newPath == "/" {
		return errStr("faultyvfs: cannot rename root")
	}
	oldDir, oldName := splitPath(oldPath)
	ods, ok := v.dirs[oldDir]
	if !ok {
		return errStr("faultyvfs: no such directory " + oldDir)
	}
	de, ok := ods.cur[oldName]
	if !ok {
		return errStr("faultyvfs: no such file or directory " + oldPath)
	}
	newDir, newName := splitPath(newPath)
	nds, ok := v.dirs[newDir]
	if !ok {
		return errStr("faultyvfs: no such directory " + newDir)
	}
	if de.dir && newDir == oldPath {
		return errStr("faultyvfs: cannot move directory into itself")
	}
	seq := v.nextSeq()
	ods.pending = append(ods.pending, metaOp{
		kind: mRename, seq: seq, name: oldName, newName: newName,
	})
	// Replacing an existing destination is itself a directory mutation that
	// must survive the same durability barrier.
	if existing, ok := nds.cur[newName]; ok {
		if existing.dir {
			return errStr("faultyvfs: cannot replace directory " + newPath)
		}
		nds.pending = append(nds.pending, metaOp{
			kind: mRemove, seq: seq, name: newName, ref: existing,
		})
	}
	if ods != nds {
		nds.pending = append(nds.pending, metaOp{
			kind: mRename, seq: seq, name: oldName, newName: newName, ref: de,
		})
	}
	delete(ods.cur, oldName)
	nds.cur[newName] = de
	if de.dir {
		delete(v.dirs, oldPath)
		v.dirs[newPath] = &dirState{cur: map[string]dentry{}, dur: map[string]dentry{}}
	}
	v.journal = append(v.journal, OpRecord{
		Seq: seq, Kind: OpRename, Inode: de.inode,
		Path: oldPath, NewPath: newPath, Dir: newDir, Length: int64(len(newName)),
	})
	return nil
}

// Remove deletes a directory entry. Empty directories and files are allowed.
// The inode stays alive while open handles reference it.
func (v *VFS) Remove(p string) error {
	p = cleanPath(p)
	v.mu.Lock()
	defer v.mu.Unlock()
	if p == "/" {
		return errStr("faultyvfs: cannot remove root")
	}
	dir, name := splitPath(p)
	ds, ok := v.dirs[dir]
	if !ok {
		return errStr("faultyvfs: no such directory " + dir)
	}
	de, ok := ds.cur[name]
	if !ok {
		return errStr("faultyvfs: no such file or directory " + p)
	}
	if de.dir {
		sub := v.dirs[p]
		if sub != nil && len(sub.cur) > 0 {
			return errStr("faultyvfs: directory not empty " + p)
		}
	}
	seq := v.nextSeq()
	delete(ds.cur, name)
	ds.pending = append(ds.pending, metaOp{
		kind: mRemove, seq: seq, name: name, ref: de,
	})
	if de.dir {
		delete(v.dirs, p)
	}
	v.journal = append(v.journal, OpRecord{Seq: seq, Kind: OpRemove, Inode: de.inode, Path: p, Dir: dir})
	return nil
}

// SyncDir persists all currently pending directory entries of dir (fsync on
// the directory file descriptor). Pending entries older than this call all
// become durable; later mutations remain volatile.
func (v *VFS) SyncDir(dir string) error {
	dir = cleanPath(dir)
	v.mu.Lock()
	defer v.mu.Unlock()
	ds, ok := v.dirs[dir]
	if !ok {
		return errStr("faultyvfs: no such directory " + dir)
	}
	// Every pending meta op has already been applied to ds.cur when it was
	// journaled, so durability is simply a snapshot of the current entries.
	applied := make(map[string]dentry, len(ds.cur))
	for k, val := range ds.cur {
		applied[k] = val
	}
	ds.dur = applied
	ds.pending = nil
	ds.syncSeq = v.journalOp(OpDirSync, 0, dir, dir, 0, 0)
	return nil
}

// Stat returns metadata for a live entry.
func (v *VFS) Stat(p string) (FileInfo, error) {
	p = cleanPath(p)
	v.mu.Lock()
	defer v.mu.Unlock()
	in, _, _, err := v.lookupLocked(p)
	if err != nil {
		return FileInfo{}, err
	}
	if in == nil {
		return FileInfo{Path: p, Dir: true}, nil
	}
	dirty := 0
	for _, versions := range in.dirty {
		for _, ver := range versions {
			if ver.seq > in.syncedSeq {
				dirty++
				break
			}
		}
	}
	return FileInfo{
		Path:         p,
		Dir:          in.dir,
		Size:         in.curLen,
		DurableSize:  in.durLen,
		DirtyBlocks:  dirty,
		LastFileSync: in.fileSyncSeq,
	}, nil
}

// ReadDir lists the current names in a directory, sorted.
func (v *VFS) ReadDir(dir string) ([]string, error) {
	dir = cleanPath(dir)
	v.mu.Lock()
	defer v.mu.Unlock()
	ds, ok := v.dirs[dir]
	if !ok {
		return nil, errStr("faultyvfs: no such directory " + dir)
	}
	names := make([]string, 0, len(ds.cur))
	for name := range ds.cur {
		names = append(names, name)
	}
	sort.Strings(names)
	return names, nil
}

// Journal returns a defensive copy of the full operation journal.
func (v *VFS) Journal() []OpRecord {
	v.mu.RLock()
	defer v.mu.RUnlock()
	out := make([]OpRecord, len(v.journal))
	copy(out, v.journal)
	return out
}

// OpenHandles returns a defensive snapshot of all open file handles.
func (v *VFS) OpenHandles() []HandleInfo {
	v.mu.RLock()
	defer v.mu.RUnlock()
	out := make([]HandleInfo, 0, len(v.handles))
	for f := range v.handles {
		out = append(out, HandleInfo{Inode: f.inode, Path: f.path, Flags: f.flags, Offset: f.offset})
	}
	return out
}

func errStr(s string) error { return &vfsError{msg: s} }

type vfsError struct{ msg string }

func (e *vfsError) Error() string { return e.msg }
