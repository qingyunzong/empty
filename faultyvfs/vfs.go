// Package faultyvfs implements an in-memory, fault-injecting virtual file
// system for storage-engine crash-safety testing.
//
// The VFS precisely models the weak durability guarantees of real operating
// systems and disk drives:
//
//   - Buffered writes live in a per-file dirty block cache until File.Sync
//     (fsync). Every block keeps every historical write version so that crash
//     images can model out-of-order persistence (an older write landing while
//     a newer one is lost).
//   - Directory entries created by Create, Mkdir, Rename and Remove are only
//     durable after SyncDir (fsync of the parent directory). Without it, a
//     crash may lose new files, resurrect removed ones or revert a rename.
//   - A crash image may tear a single sector: part of the sector contains the
//     new bytes while the remainder reads as zeros or the previous contents.
//
// All state is guarded by a single RWMutex so the VFS is safe for concurrent
// use, including concurrent Crash snapshots, under `go test -race`.
package faultyvfs

import (
	"errors"
	"path"
	"sync"
)

// Default on-disk geometry. BlockSize mirrors a typical OS page size and
// SectorSize a typical disk sector that can survive a torn write.
const (
	DefaultBlockSize  = 4096
	DefaultSectorSize = 512
)

// Open flags accepted by OpenFile. They mirror os.O_* semantics but use
// package-local values so the VFS stays platform independent.
const (
	O_RDONLY = 1 << iota
	O_WRONLY
	O_RDWR
	O_CREATE
	O_TRUNC
	O_APPEND
)

// OpKind identifies a journaled VFS operation.
type OpKind uint8

const (
	OpUnknown OpKind = iota
	OpOpen
	OpClose
	OpCreate
	OpMkdir
	OpWrite
	OpTruncate
	OpFileSync
	OpRename
	OpRemove
	OpDirSync
)

func (k OpKind) String() string {
	switch k {
	case OpOpen:
		return "open"
	case OpClose:
		return "close"
	case OpCreate:
		return "create"
	case OpMkdir:
		return "mkdir"
	case OpWrite:
		return "write"
	case OpTruncate:
		return "truncate"
	case OpFileSync:
		return "file-sync"
	case OpRename:
		return "rename"
	case OpRemove:
		return "remove"
	case OpDirSync:
		return "dir-sync"
	default:
		return "unknown"
	}
}

// OpRecord is one entry of the durable operation journal. The journal is the
// basis for locating unsynchronized vulnerabilities after a crash.
type OpRecord struct {
	Seq   int64
	Kind  OpKind
	Inode uint64
	Path  string
	Dir   string
	// NewPath is set on rename records to the destination path.
	NewPath string
	Offset  int64
	Length  int64
}

// Options configures a VFS. Zero values fall back to the defaults.
type Options struct {
	BlockSize  int
	SectorSize int
}

// HandleInfo describes a currently open file handle.
type HandleInfo struct {
	Inode  uint64
	Path   string
	Flags  int
	Offset int64
}

// FileInfo is the metadata returned by Stat.
type FileInfo struct {
	Path         string
	Dir          bool
	Size         int64
	DurableSize  int64
	DirtyBlocks  int
	LastFileSync int64
}

type dentry struct {
	inode uint64
	dir   bool
}

type blockVersion struct {
	seq  int64
	data []byte
}

type inode struct {
	id          uint64
	dir         bool
	cur         map[uint64][]byte // current page-cache view
	dur         map[uint64][]byte // last fsync'ed view
	dirty       map[uint64][]blockVersion
	curLen      int64
	durLen      int64
	fileSyncSeq int64
	syncedSeq   int64
}

type metaKind uint8

const (
	mCreate metaKind = iota + 1
	mRemove
	mRename
)

type metaOp struct {
	kind    metaKind
	seq     int64
	name    string
	newName string
	ref     dentry
}

type dirState struct {
	cur     map[string]dentry
	dur     map[string]dentry
	pending []metaOp
	syncSeq int64
}

// VFS is the fault injecting virtual file system.
type VFS struct {
	mu      sync.RWMutex
	block   int
	sector  int
	inodes  map[uint64]*inode
	dirs    map[string]*dirState
	handles map[*File]struct{}
	journal []OpRecord
	nextID  uint64
	seq     int64
}

// File is an open file handle.
type File struct {
	vfs    *VFS
	inode  uint64
	path   string
	flags  int
	offset int64
	closed bool
}

// New creates an empty VFS containing only the root directory.
func New(opts Options) *VFS {
	block := opts.BlockSize
	if block <= 0 {
		block = DefaultBlockSize
	}
	sector := opts.SectorSize
	if sector <= 0 {
		sector = DefaultSectorSize
	}
	if block%sector != 0 {
		panic("faultyvfs: BlockSize must be a multiple of SectorSize")
	}
	v := &VFS{
		block:   block,
		sector:  sector,
		inodes:  map[uint64]*inode{},
		dirs:    map[string]*dirState{},
		handles: map[*File]struct{}{},
	}
	v.dirs["/"] = &dirState{cur: map[string]dentry{}, dur: map[string]dentry{}}
	return v
}

// BlockSize reports the configured block (page) size.
func (v *VFS) BlockSize() int { return v.block }

// SectorSize reports the configured sector size.
func (v *VFS) SectorSize() int { return v.sector }

func cleanPath(p string) string {
	if p == "" {
		return "/"
	}
	if p[0] != '/' {
		p = "/" + p
	}
	if c := path.Clean(p); c == "." {
		return "/"
	} else {
		return c
	}
}

func splitPath(p string) (dir, name string) {
	d, n := path.Split(p)
	if d == "" || d == "/" {
		return "/", n
	}
	return cleanPath(d), n
}

func (v *VFS) nextSeq() int64 {
	v.seq++
	return v.seq
}

func (v *VFS) journalOp(kind OpKind, id uint64, p, dir string, off, length int64) int64 {
	seq := v.nextSeq()
	v.journal = append(v.journal, OpRecord{
		Seq: seq, Kind: kind, Inode: id, Path: p, Dir: dir,
		Offset: off, Length: length,
	})
	return seq
}

func (v *VFS) newInode(isDir bool) *inode {
	v.nextID++
	return &inode{
		id:    v.nextID,
		dir:   isDir,
		cur:   map[uint64][]byte{},
		dur:   map[uint64][]byte{},
		dirty: map[uint64][]blockVersion{},
	}
}

func (v *VFS) lookupLocked(p string) (*inode, *dirState, string, error) {
	p = cleanPath(p)
	if p == "/" {
		return nil, v.dirs["/"], "/", nil
	}
	dir, name := splitPath(p)
	ds, ok := v.dirs[dir]
	if !ok {
		return nil, nil, "", errors.New("faultyvfs: no such directory " + dir)
	}
	de, ok := ds.cur[name]
	if !ok {
		return nil, nil, "", errors.New("faultyvfs: no such file or directory " + p)
	}
	return v.inodes[de.inode], ds, name, nil
}

// Mkdir creates a directory. The entry is only durable after SyncDir on the
// parent directory.
func (v *VFS) Mkdir(p string) error {
	p = cleanPath(p)
	v.mu.Lock()
	defer v.mu.Unlock()
	if p == "/" {
		return errors.New("faultyvfs: root already exists")
	}
	parent, name := splitPath(p)
	pds, ok := v.dirs[parent]
	if !ok {
		return errors.New("faultyvfs: no such directory " + parent)
	}
	if _, exists := pds.cur[name]; exists {
		return errors.New("faultyvfs: " + p + " already exists")
	}
	in := v.newInode(true)
	v.inodes[in.id] = in
	v.dirs[p] = &dirState{cur: map[string]dentry{}, dur: map[string]dentry{}}
	seq := v.nextSeq()
	pds.cur[name] = dentry{inode: in.id, dir: true}
	pds.pending = append(pds.pending, metaOp{
		kind: mCreate, seq: seq, name: name,
		ref: dentry{inode: in.id, dir: true},
	})
	v.journal = append(v.journal, OpRecord{Seq: seq, Kind: OpMkdir, Inode: in.id, Path: p, Dir: parent})
	return nil
}

// OpenFile opens or creates a file. Supported flags: O_RDONLY, O_WRONLY,
// O_RDWR, O_CREATE, O_TRUNC and O_APPEND.
func (v *VFS) OpenFile(p string, flags int) (*File, error) {
	p = cleanPath(p)
	v.mu.Lock()
	defer v.mu.Unlock()
	dir, name := splitPath(p)
	ds, ok := v.dirs[dir]
	if !ok {
		return nil, errors.New("faultyvfs: no such directory " + dir)
	}
	de, exists := ds.cur[name]
	var in *inode
	if !exists {
		if flags&O_CREATE == 0 {
			return nil, errors.New("faultyvfs: no such file " + p)
		}
		in = v.newInode(false)
		v.inodes[in.id] = in
		seq := v.nextSeq()
		de = dentry{inode: in.id}
		ds.cur[name] = de
		ds.pending = append(ds.pending, metaOp{kind: mCreate, seq: seq, name: name, ref: de})
		v.journal = append(v.journal, OpRecord{Seq: seq, Kind: OpCreate, Inode: in.id, Path: p, Dir: dir})
	} else {
		if de.dir {
			return nil, errors.New("faultyvfs: " + p + " is a directory")
		}
		in = v.inodes[de.inode]
		if flags&O_TRUNC != 0 && in.curLen != 0 {
			in.cur = map[uint64][]byte{}
			in.curLen = 0
			v.journalOp(OpTruncate, in.id, p, dir, 0, 0)
		}
	}
	f := &File{vfs: v, inode: in.id, path: p, flags: flags}
	if flags&O_APPEND != 0 {
		f.offset = in.curLen
	}
	v.handles[f] = struct{}{}
	v.journalOp(OpOpen, in.id, p, dir, 0, 0)
	return f, nil
}

// Create creates or truncates a file for read/write access.
func (v *VFS) Create(p string) (*File, error) {
	return v.OpenFile(p, O_RDWR|O_CREATE|O_TRUNC)
}

// Open opens an existing file read/write.
func (v *VFS) Open(p string) (*File, error) {
	return v.OpenFile(p, O_RDWR)
}
