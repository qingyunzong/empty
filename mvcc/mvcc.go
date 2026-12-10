// Package mvcc re-exports the module's MVCC index under the
// prescreen.local/ps-92561f09ad/mvcc import path.
package mvcc

import base "prescreen.local/ps-92561f09ad"

type (
	Index       = base.Index
	MVCCIndex   = base.MVCCIndex
	Store       = base.Store
	Engine      = base.Engine
	Snapshot    = base.Snapshot
	Reader      = base.Reader
	Transaction = base.Transaction
	Iterator    = base.Iterator
	Options     = base.Options
	Config      = base.Config
	Option      = base.Option
	Stats       = base.Stats
	Key         = base.Key
	Value       = base.Value
	Sequence    = base.Sequence
)

var (
	ErrClosed           = base.ErrClosed
	ErrSnapshotClosed   = base.ErrSnapshotClosed
	ErrReadOnly         = base.ErrReadOnly
	ErrUnsupportedKey   = base.ErrUnsupportedKey
	ErrUnsupportedValue = base.ErrUnsupportedValue
	ErrInvalidPath      = base.ErrInvalidPath
	ErrNotPersistent    = base.ErrNotPersistent
	ErrCorrupt          = base.ErrCorrupt
)

func New(opts ...Option) *Index          { return base.New(opts...) }
func NewIndex(opts ...Option) *Index     { return base.New(opts...) }
func NewMVCCIndex(opts ...Option) *Index { return base.New(opts...) }
func NewMemory(opts ...Option) *Index    { return base.New(opts...) }
func InMemory(opts ...Option) *Index     { return base.New(opts...) }
func Open(dir string, opts ...Option) (*Index, error) {
	return base.Open(dir, opts...)
}
func OpenIndex(dir string, opts ...Option) (*Index, error) {
	return base.Open(dir, opts...)
}
func OpenMVCCIndex(dir string, opts ...Option) (*Index, error) {
	return base.Open(dir, opts...)
}
func MustOpen(dir string, opts ...Option) *Index { return base.MustOpen(dir, opts...) }
func DefaultOptions() Options                    { return base.DefaultOptions() }

func WithShards(n int) Option             { return base.WithShards(n) }
func WithGCInterval(n int) Option         { return base.WithGCInterval(n) }
func WithGCOnSnapshotClose(v bool) Option { return base.WithGCOnSnapshotClose(v) }
func WithSyncWrites(v bool) Option        { return base.WithSyncWrites(v) }
func WithCheckpointOnClose(v bool) Option { return base.WithCheckpointOnClose(v) }
func WithReadOnly(v bool) Option          { return base.WithReadOnly(v) }
func WithMaxValueBytes(n int) Option      { return base.WithMaxValueBytes(n) }
