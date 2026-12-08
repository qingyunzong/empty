package nfs4

import (
	"fmt"

	"prescreen.local/ps-ffec415cd7/xdr"
)

// RequestOperation is one typed COMPOUND request union arm after its opcode.
type RequestOperation interface {
	OpCode() OpCode
	EncodeArgs(w *xdr.Writer) error
}

// ResultOperation is one typed COMPOUND response union arm. EncodeResult must
// write the per-operation nfsstat4 status followed by any status-selected
// success or error-specific fields.
type ResultOperation interface {
	OpCode() OpCode
	EncodeResult(w *xdr.Writer) error
}

// EmptyRequest is an operation whose argument arm is void.
type EmptyRequest struct {
	Op OpCode
}

// OpCode implements RequestOperation.
func (r *EmptyRequest) OpCode() OpCode { return r.Op }

// EncodeArgs implements RequestOperation.
func (r *EmptyRequest) EncodeArgs(*xdr.Writer) error { return nil }

// NewPutRootFHRequest returns OP_PUTROOTFH, which takes no arguments.
func NewPutRootFHRequest() *EmptyRequest { return &EmptyRequest{Op: OpPutRootFH} }

// NewPutPubFHRequest returns OP_PUTPUBFH, which takes no arguments.
func NewPutPubFHRequest() *EmptyRequest { return &EmptyRequest{Op: OpPutPubFH} }

// NewGetFHRequest returns OP_GETFH, which takes no arguments.
func NewGetFHRequest() *EmptyRequest { return &EmptyRequest{Op: OpGetFH} }

// NewSaveFHRequest returns OP_SAVEFH, which takes no arguments.
func NewSaveFHRequest() *EmptyRequest { return &EmptyRequest{Op: OpSaveFH} }

// NewLookupRootRequest returns OP_LOOKUP_ROOT, which takes no arguments.
func NewLookupRootRequest() *EmptyRequest { return &EmptyRequest{Op: OpLookupRoot} }

// FileHandleRequest covers operations whose argument is a single nfs_fh4.
// The Op field selects OP_PUTFH, OP_RESTOREFH, or another compatible code.
type FileHandleRequest struct {
	Op     OpCode
	Handle FileHandle
}

// OpCode implements RequestOperation.
func (r *FileHandleRequest) OpCode() OpCode { return r.Op }

// EncodeArgs implements RequestOperation.
func (r *FileHandleRequest) EncodeArgs(w *xdr.Writer) error {
	if r == nil {
		return fmt.Errorf("nil file handle operation")
	}
	return r.Handle.EncodeXDR(w)
}

// NewPutFHRequest creates an OP_PUTFH request.
func NewPutFHRequest(handle FileHandle) *FileHandleRequest {
	return &FileHandleRequest{Op: OpPutFH, Handle: handle}
}

// NewRestoreFHRequest creates an OP_RESTOREFH request.
func NewRestoreFHRequest(handle FileHandle) *FileHandleRequest {
	return &FileHandleRequest{Op: OpRestoreFH, Handle: handle}
}

// GetAttrArgs is GETATTR4args. NFSv4 GETATTR uses the COMPOUND current file
// handle, so the argument contains only the requested attribute bitmap.
type GetAttrArgs struct {
	Request AttributeBitmap
}

// OpCode implements RequestOperation.
func (a *GetAttrArgs) OpCode() OpCode { return OpGetAttr }

// DecodeGetAttrArgs reads GETATTR4args after the opcode.
func DecodeGetAttrArgs(r *xdr.Reader) (*GetAttrArgs, error) {
	mask, err := DecodeAttributeBitmap(r)
	if err != nil {
		return nil, err
	}
	return &GetAttrArgs{Request: mask}, nil
}

// EncodeArgs implements RequestOperation.
func (a *GetAttrArgs) EncodeArgs(w *xdr.Writer) error {
	if a == nil {
		return fmt.Errorf("nil GETATTR arguments")
	}
	return a.Request.EncodeXDR(w)
}

// LookupArgs is LOOKUP4args.
type LookupArgs struct {
	Name string
}

// OpCode implements RequestOperation.
func (a *LookupArgs) OpCode() OpCode { return OpLookup }

// DecodeLookupArgs reads LOOKUP4args after the opcode.
func DecodeLookupArgs(r *xdr.Reader) (*LookupArgs, error) {
	name, err := r.ReadUTF8String()
	if err != nil {
		return nil, fmt.Errorf("decode lookup name: %w", err)
	}
	if len(name) > MaxNameLength {
		return nil, fmt.Errorf("lookup name length %d exceeds %d: %w", len(name), MaxNameLength, xdr.ErrLength)
	}
	return &LookupArgs{Name: name}, nil
}

// EncodeArgs implements RequestOperation.
func (a *LookupArgs) EncodeArgs(w *xdr.Writer) error {
	if a == nil {
		return fmt.Errorf("nil LOOKUP arguments")
	}
	if len(a.Name) > MaxNameLength {
		return fmt.Errorf("lookup name length %d exceeds %d: %w", len(a.Name), MaxNameLength, xdr.ErrLength)
	}
	return w.WriteString(a.Name)
}

// ReadArgs is READ4args.
type ReadArgs struct {
	StateID StateID
	Offset  uint64
	Count   uint32
}

// OpCode implements RequestOperation.
func (a *ReadArgs) OpCode() OpCode { return OpRead }

// DecodeReadArgs reads READ4args after the opcode.
func DecodeReadArgs(r *xdr.Reader) (*ReadArgs, error) {
	args := &ReadArgs{}
	var err error
	if args.StateID, err = DecodeStateID(r); err != nil {
		return nil, err
	}
	if args.Offset, err = r.ReadUint64(); err != nil {
		return nil, fmt.Errorf("decode READ offset: %w", err)
	}
	if args.Count, err = r.ReadUint32(); err != nil {
		return nil, fmt.Errorf("decode READ count: %w", err)
	}
	return args, nil
}

// EncodeArgs implements RequestOperation.
func (a *ReadArgs) EncodeArgs(w *xdr.Writer) error {
	if a == nil {
		return fmt.Errorf("nil READ arguments")
	}
	a.StateID.EncodeXDR(w)
	w.WriteUint64(a.Offset)
	w.WriteUint32(a.Count)
	return nil
}

// WriteArgs is WRITE4args.
type WriteArgs struct {
	StateID StateID
	Offset  uint64
	Stable  StableHow
	Data    []byte
}

// OpCode implements RequestOperation.
func (a *WriteArgs) OpCode() OpCode { return OpWrite }

// DecodeWriteArgs reads WRITE4args after the opcode. Data aliases the packet.
func DecodeWriteArgs(r *xdr.Reader) (*WriteArgs, error) {
	args := &WriteArgs{}
	var err error
	if args.StateID, err = DecodeStateID(r); err != nil {
		return nil, err
	}
	if args.Offset, err = r.ReadUint64(); err != nil {
		return nil, fmt.Errorf("decode WRITE offset: %w", err)
	}
	stableValue, err := r.ReadUint32()
	if err != nil {
		return nil, fmt.Errorf("decode WRITE stable: %w", err)
	}
	args.Stable = StableHow(stableValue)
	if !args.Stable.Valid() {
		return nil, fmt.Errorf("WRITE stable_how %d: %w", stableValue, ErrInvalidStableHow)
	}
	args.Data, err = r.ReadOpaque()
	if err != nil {
		return nil, fmt.Errorf("decode WRITE data: %w", err)
	}
	return args, nil
}

// EncodeArgs implements RequestOperation.
func (a *WriteArgs) EncodeArgs(w *xdr.Writer) error {
	if a == nil {
		return fmt.Errorf("nil WRITE arguments")
	}
	if !a.Stable.Valid() {
		return fmt.Errorf("WRITE stable_how %d: %w", a.Stable, ErrInvalidStableHow)
	}
	a.StateID.EncodeXDR(w)
	w.WriteUint64(a.Offset)
	w.WriteUint32(uint32(a.Stable))
	return w.WriteOpaque(a.Data)
}

// CloseArgs is CLOSE4args.
type CloseArgs struct {
	SeqID   uint32
	StateID StateID
}

// OpCode implements RequestOperation.
func (a *CloseArgs) OpCode() OpCode { return OpClose }

// DecodeCloseArgs reads CLOSE4args after the opcode.
func DecodeCloseArgs(r *xdr.Reader) (*CloseArgs, error) {
	args := &CloseArgs{}
	var err error
	if args.SeqID, err = r.ReadUint32(); err != nil {
		return nil, fmt.Errorf("decode CLOSE seqid: %w", err)
	}
	args.StateID, err = DecodeStateID(r)
	if err != nil {
		return nil, err
	}
	return args, nil
}

// EncodeArgs implements RequestOperation.
func (a *CloseArgs) EncodeArgs(w *xdr.Writer) error {
	if a == nil {
		return fmt.Errorf("nil CLOSE arguments")
	}
	w.WriteUint32(a.SeqID)
	a.StateID.EncodeXDR(w)
	return nil
}

// CommitArgs is COMMIT4args.
type CommitArgs struct {
	Offset uint64
	Count  uint32
}

// OpCode implements RequestOperation.
func (a *CommitArgs) OpCode() OpCode { return OpCommit }

// DecodeCommitArgs reads COMMIT4args after the opcode.
func DecodeCommitArgs(r *xdr.Reader) (*CommitArgs, error) {
	args := &CommitArgs{}
	var err error
	if args.Offset, err = r.ReadUint64(); err != nil {
		return nil, fmt.Errorf("decode COMMIT offset: %w", err)
	}
	if args.Count, err = r.ReadUint32(); err != nil {
		return nil, fmt.Errorf("decode COMMIT count: %w", err)
	}
	return args, nil
}

// EncodeArgs implements RequestOperation.
func (a *CommitArgs) EncodeArgs(w *xdr.Writer) error {
	if a == nil {
		return fmt.Errorf("nil COMMIT arguments")
	}
	w.WriteUint64(a.Offset)
	w.WriteUint32(a.Count)
	return nil
}

// StatusResult is a result arm containing only the per-operation status.
type StatusResult struct {
	Op     OpCode
	Status Status
}

// OpCode implements ResultOperation.
func (r *StatusResult) OpCode() OpCode { return r.Op }

// EncodeResult implements ResultOperation.
func (r *StatusResult) EncodeResult(w *xdr.Writer) error {
	if r == nil {
		return fmt.Errorf("nil status result")
	}
	w.WriteUint32(uint32(r.Status))
	return nil
}

// FileHandleResult is a result whose success arm contains nfs_fh4.
// It is used by GETFH and LOOKUP.
type FileHandleResult struct {
	Op     OpCode
	Status Status
	Handle FileHandle
}

// OpCode implements ResultOperation.
func (r *FileHandleResult) OpCode() OpCode { return r.Op }

// EncodeResult implements ResultOperation.
func (r *FileHandleResult) EncodeResult(w *xdr.Writer) error {
	if r == nil {
		return fmt.Errorf("nil file handle result")
	}
	w.WriteUint32(uint32(r.Status))
	if r.Status == StatusOK {
		return r.Handle.EncodeXDR(w)
	}
	return nil
}

// GetAttrResult is GETATTR4res.
type GetAttrResult struct {
	Status     Status
	Attributes *Fattr
}

// OpCode implements ResultOperation.
func (r *GetAttrResult) OpCode() OpCode { return OpGetAttr }

// EncodeResult implements ResultOperation.
func (r *GetAttrResult) EncodeResult(w *xdr.Writer) error {
	if r == nil {
		return fmt.Errorf("nil GETATTR result")
	}
	w.WriteUint32(uint32(r.Status))
	if r.Status == StatusOK {
		return r.Attributes.EncodeXDR(w)
	}
	return nil
}

// ReadResult is READ4res. Data aliases the decoded packet.
type ReadResult struct {
	Status Status
	EOF    bool
	Data   []byte
}

// OpCode implements ResultOperation.
func (r *ReadResult) OpCode() OpCode { return OpRead }

// EncodeResult implements ResultOperation.
func (r *ReadResult) EncodeResult(w *xdr.Writer) error {
	if r == nil {
		return fmt.Errorf("nil READ result")
	}
	w.WriteUint32(uint32(r.Status))
	if r.Status == StatusOK {
		w.WriteBool(r.EOF)
		return w.WriteOpaque(r.Data)
	}
	return nil
}

// WriteResult is WRITE4res.
type WriteResult struct {
	Status    Status
	Count     uint32
	Committed StableHow
}

// OpCode implements ResultOperation.
func (r *WriteResult) OpCode() OpCode { return OpWrite }

// EncodeResult implements ResultOperation.
func (r *WriteResult) EncodeResult(w *xdr.Writer) error {
	if r == nil {
		return fmt.Errorf("nil WRITE result")
	}
	if r.Status == StatusOK && !r.Committed.Valid() {
		return fmt.Errorf("WRITE committed stable_how %d: %w", r.Committed, ErrInvalidStableHow)
	}
	w.WriteUint32(uint32(r.Status))
	if r.Status == StatusOK {
		w.WriteUint32(r.Count)
		w.WriteUint32(uint32(r.Committed))
	}
	return nil
}

// CloseResult is CLOSE4res. On success it contains the updated open stateid.
type CloseResult struct {
	Status  Status
	StateID StateID
}

// OpCode implements ResultOperation.
func (r *CloseResult) OpCode() OpCode { return OpClose }

// EncodeResult implements ResultOperation.
func (r *CloseResult) EncodeResult(w *xdr.Writer) error {
	if r == nil {
		return fmt.Errorf("nil CLOSE result")
	}
	w.WriteUint32(uint32(r.Status))
	if r.Status == StatusOK {
		r.StateID.EncodeXDR(w)
	}
	return nil
}

// CommitResult is COMMIT4res.
type CommitResult struct {
	Status    Status
	Committed StableHow
}

// OpCode implements ResultOperation.
func (r *CommitResult) OpCode() OpCode { return OpCommit }

// EncodeResult implements ResultOperation.
func (r *CommitResult) EncodeResult(w *xdr.Writer) error {
	if r == nil {
		return fmt.Errorf("nil COMMIT result")
	}
	if r.Status == StatusOK && !r.Committed.Valid() {
		return fmt.Errorf("COMMIT committed stable_how %d: %w", r.Committed, ErrInvalidStableHow)
	}
	w.WriteUint32(uint32(r.Status))
	if r.Status == StatusOK {
		w.WriteUint32(uint32(r.Committed))
	}
	return nil
}

// LayoutGetResult is LAYOUTGET4res. The protocol union selects either the
// success body or the NFS4ERR_LAYOUTTRYLATER boolean based on status.
type LayoutGetResult struct {
	Status   Status
	OK       *LayoutGetOK
	TryLater *LayoutTryLater
}

// OpCode implements ResultOperation.
func (r *LayoutGetResult) OpCode() OpCode { return OpLayoutGet }

// EncodeResult implements ResultOperation.
func (r *LayoutGetResult) EncodeResult(w *xdr.Writer) error {
	if r == nil {
		return fmt.Errorf("nil LAYOUTGET result")
	}
	w.WriteUint32(uint32(r.Status))
	switch r.Status {
	case StatusOK:
		if r.OK == nil {
			return fmt.Errorf("LAYOUTGET success result requires OK body")
		}
		return r.OK.EncodeOK(w)
	case StatusLayoutTryLater:
		if r.TryLater == nil {
			r.TryLater = &LayoutTryLater{}
		}
		r.TryLater.Encode(w)
		return nil
	default:
		return nil
	}
}
