package faultyvfs

import (
	"errors"
	"io"
)

func (f *File) writable() bool {
	return f.flags&(O_WRONLY|O_RDWR) != 0
}

// Write writes p at the current offset, updating the dirty block cache. Each
// touched block stores a new immutable version tagged with the journal seq.
func (f *File) Write(p []byte) (int, error) {
	v := f.vfs
	v.mu.Lock()
	defer v.mu.Unlock()
	if f.closed {
		return 0, errors.New("faultyvfs: write on closed file")
	}
	in := v.inodes[f.inode]
	if !f.writable() {
		return 0, errors.New("faultyvfs: file not opened for writing")
	}
	off := f.offset
	if f.flags&O_APPEND != 0 {
		off = in.curLen
	}
	if len(p) == 0 {
		return 0, nil
	}
	bs := int64(v.block)
	end := off + int64(len(p))
	first := off / bs
	last := (end - 1) / bs
	for idx := first; idx <= last; idx++ {
		bStart := idx * bs
		lo := off
		if bStart > lo {
			lo = bStart
		}
		hi := end
		if bStart+bs < hi {
			hi = bStart + bs
		}
		block := make([]byte, bs)
		if old := in.cur[uint64(idx)]; old != nil {
			copy(block, old)
		}
		copy(block[lo-bStart:hi-bStart], p[lo-off:hi-off])
		in.cur[uint64(idx)] = block
		seq := v.nextSeq()
		in.dirty[uint64(idx)] = append(in.dirty[uint64(idx)], blockVersion{seq: seq, data: block})
	}
	if end > in.curLen {
		in.curLen = end
	}
	f.offset = end
	v.journal = append(v.journal, OpRecord{
		Seq: v.seq, Kind: OpWrite, Inode: in.id, Path: f.path,
		Offset: off, Length: int64(len(p)),
	})
	return len(p), nil
}

// Read reads from the current offset of the in-memory page-cache view.
func (f *File) Read(p []byte) (int, error) {
	v := f.vfs
	v.mu.Lock()
	defer v.mu.Unlock()
	if f.closed {
		return 0, errors.New("faultyvfs: read on closed file")
	}
	in := v.inodes[f.inode]
	if f.offset >= in.curLen {
		return 0, io.EOF
	}
	n := 0
	for n < len(p) {
		if f.offset >= in.curLen {
			break
		}
		bs := int64(v.block)
		idx := uint64(f.offset / bs)
		block := in.cur[idx]
		if block == nil {
			block = make([]byte, bs)
		}
		start := f.offset % bs
		take := int(bs - start)
		if take > len(p)-n {
			take = len(p) - n
		}
		if int64(n)+int64(take) > in.curLen-f.offset {
			take = int(in.curLen - f.offset)
		}
		copy(p[n:n+take], block[start:start+int64(take)])
		n += take
		f.offset += int64(take)
	}
	if n == 0 {
		return 0, io.EOF
	}
	return n, nil
}

// ReadAt reads at an absolute offset without moving the file offset.
func (f *File) ReadAt(p []byte, off int64) (int, error) {
	v := f.vfs
	v.mu.Lock()
	defer v.mu.Unlock()
	if f.closed {
		return 0, errors.New("faultyvfs: read on closed file")
	}
	in := v.inodes[f.inode]
	if off >= in.curLen {
		return 0, io.EOF
	}
	n := 0
	bs := int64(v.block)
	for n < len(p) && off+int64(n) < in.curLen {
		pos := off + int64(n)
		idx := uint64(pos / bs)
		block := in.cur[idx]
		if block == nil {
			block = make([]byte, bs)
		}
		start := pos % bs
		take := int(bs - start)
		if take > len(p)-n {
			take = len(p) - n
		}
		if int64(take) > in.curLen-pos {
			take = int(in.curLen - pos)
		}
		copy(p[n:n+take], block[start:start+int64(take)])
		n += take
	}
	if n < len(p) {
		return n, io.EOF
	}
	return n, nil
}

// Seek changes the file offset. whence follows io.SeekStart/Current/End.
func (f *File) Seek(offset int64, whence int) (int64, error) {
	v := f.vfs
	v.mu.Lock()
	defer v.mu.Unlock()
	if f.closed {
		return 0, errors.New("faultyvfs: seek on closed file")
	}
	in := v.inodes[f.inode]
	switch whence {
	case io.SeekStart:
	case io.SeekCurrent:
		offset += f.offset
	case io.SeekEnd:
		offset += in.curLen
	default:
		return 0, errors.New("faultyvfs: unsupported whence")
	}
	if offset < 0 {
		return 0, errors.New("faultyvfs: negative offset")
	}
	f.offset = offset
	return offset, nil
}

// Sync flushes buffered data blocks (fsync). The current block view becomes
// the durable view; dirty version history up to this point can be discarded.
// Sync does not persist the parent directory entry: use VFS.SyncDir for that.
func (f *File) Sync() error {
	v := f.vfs
	v.mu.Lock()
	defer v.mu.Unlock()
	if f.closed {
		return errors.New("faultyvfs: sync on closed file")
	}
	in := v.inodes[f.inode]
	in.dur = make(map[uint64][]byte, len(in.cur))
	for idx, block := range in.cur {
		cp := make([]byte, len(block))
		copy(cp, block)
		in.dur[idx] = cp
	}
	// Dirty version history is retained in full: a post-sync rewrite of a
	// block can still crash back to an older version under weak write
	// ordering. The syncedSeq watermark lets the crash builder distinguish
	// pre-sync versions (already captured in the durable map) from new ones.
	in.durLen = in.curLen
	in.fileSyncSeq = v.journalOp(OpFileSync, in.id, f.path, "", 0, in.curLen)
	in.syncedSeq = in.fileSyncSeq
	return nil
}

// Close releases the handle. Closing does not sync data or directory entries.
func (f *File) Close() error {
	v := f.vfs
	v.mu.Lock()
	defer v.mu.Unlock()
	if f.closed {
		return errors.New("faultyvfs: file already closed")
	}
	f.closed = true
	delete(v.handles, f)
	v.journalOp(OpClose, f.inode, f.path, "", 0, 0)
	return nil
}

// Inode returns the stable inode id backing this handle.
func (f *File) Inode() uint64 { return f.inode }

// Path returns the path used to open the handle.
func (f *File) Path() string { return f.path }
