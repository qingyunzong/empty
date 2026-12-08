package nfs4

import (
	"errors"
	"fmt"

	"prescreen.local/ps-ffec415cd7/xdr"
)

// RPC and NFS program constants.
const (
	RPCVersion2     uint32 = 2
	NFSProgram      uint32 = 100003
	NFSVersion4     uint32 = 4
	NFSProcNull     uint32 = 0
	NFSProcCompound uint32 = 1
)

// Protocol safety limits. These are defensive gateway limits; they do not
// change the XDR wire format for ordinary packets.
const (
	// MaxCompoundOps is the maximum number of operations accepted in one
	// COMPOUND request/response array.
	MaxCompoundOps = 256

	// MaxFileHandleSize is NFS4_FHSIZE, the maximum variable nfs_fh4 size.
	MaxFileHandleSize = 128

	// MaxTagSize bounds a COMPOUND tag. Ordinary tags are far smaller.
	MaxTagSize = 4096

	// MaxNameLength bounds a single UTF-8 path component in decoded requests.
	MaxNameLength = 4096
)

// Sentinel decoding errors.
var (
	ErrInvalidOp           = errors.New("nfs4: invalid or unsupported compound operation discriminator")
	ErrTooManyOps          = errors.New("nfs4: compound operation count exceeds safety limit")
	ErrInvalidLayoutType   = errors.New("nfs4: invalid layout type discriminator")
	ErrInvalidLayoutMode   = errors.New("nfs4: invalid layout I/O mode")
	ErrInvalidStableHow    = errors.New("nfs4: invalid stable_how4 discriminator")
	ErrInvalidFileType     = errors.New("nfs4: invalid file type discriminator")
	ErrInvalidTag          = errors.New("nfs4: compound tag exceeds safety limit")
	ErrTrailingBytes       = errors.New("nfs4: trailing bytes after compound message")
	ErrInvalidRPC          = errors.New("nfs4: invalid RPC message")
	ErrUnsupportedRPCReply = errors.New("nfs4: unsupported RPC reply")
)

// OpCode is an NFSv4 COMPOUND operation number (nfs_opnum4).
type OpCode uint32

// Common NFSv4.0/v4.1/v4.2 operation numbers covered by the decoder.
const (
	OpAccess             OpCode = 3
	OpClose              OpCode = 4
	OpCommit             OpCode = 5
	OpCreate             OpCode = 6
	OpDeletereadir       OpCode = 7
	OpDelete             OpCode = 8
	OpGetAttr            OpCode = 9
	OpGetFH              OpCode = 10
	OpGetLink            OpCode = 11
	OpLookup             OpCode = 12
	OpLookupRoot         OpCode = 15
	OpNVerify            OpCode = 16
	OpOpen               OpCode = 18
	OpOpenConfirm        OpCode = 19
	OpOpenDowngrade      OpCode = 20
	OpPutFH              OpCode = 22
	OpPutPubFH           OpCode = 23
	OpPutRootFH          OpCode = 24
	OpRead               OpCode = 25
	OpReadLink           OpCode = 26
	OpRemove             OpCode = 27
	OpRename             OpCode = 28
	OpRenew              OpCode = 29
	OpRestoreFH          OpCode = 30
	OpSaveFH             OpCode = 31
	OpSecInfo            OpCode = 32
	OpSetAttr            OpCode = 34
	OpSetClientID        OpCode = 35
	OpSetClientIDConfirm OpCode = 36
	OpVerify             OpCode = 37
	OpWrite              OpCode = 38
	OpReleaseLockOwner   OpCode = 39
	OpBindConnToSession  OpCode = 41
	OpExchangeID         OpCode = 42
	OpCreateSession      OpCode = 43
	OpDestroySession     OpCode = 44
	OpFreeStateID        OpCode = 45
	OpWantDelegation     OpCode = 51
	OpTestStateID        OpCode = 52
	OpSequence           OpCode = 53
	OpDestroyClientID    OpCode = 57
	OpReclaimComplete    OpCode = 58
	OpReadPlus           OpCode = 59
	OpWriteSame          OpCode = 60
	OpClone              OpCode = 61
	OpCopy               OpCode = 62
	OpCopyNotify         OpCode = 63
	OpOffloadCancel      OpCode = 64
	OpOffloadStatus      OpCode = 65
	OpGetXAttr           OpCode = 67
	OpSetXAttr           OpCode = 68
	OpListXAttrs         OpCode = 69
	OpRemoveXAttr        OpCode = 70
	OpLayoutGet          OpCode = 71
	OpLayoutCommit       OpCode = 72
	OpLayoutReturn       OpCode = 73
	OpSecInfoNoName      OpCode = 74
)

// Status is nfsstat4.
type Status uint32

const (
	StatusOK                Status = 0
	StatusPerm              Status = 1
	StatusNoEnt             Status = 2
	StatusIO                Status = 5
	StatusNXIO              Status = 6
	StatusAccess            Status = 13
	StatusExist             Status = 17
	StatusXDev              Status = 18
	StatusNotDir            Status = 20
	StatusIsDir             Status = 21
	StatusInval             Status = 22
	StatusFBig              Status = 27
	StatusNoSpc             Status = 28
	StatusROFS              Status = 30
	StatusMLink             Status = 31
	StatusNameTooLong       Status = 63
	StatusNotEmpty          Status = 66
	StatusDQuot             Status = 69
	StatusStale             Status = 70
	StatusBadHandle         Status = 10001
	StatusBadCookie         Status = 10003
	StatusNotSupp           Status = 10004
	StatusTooSmall          Status = 10005
	StatusServerFault       Status = 10006
	StatusBadType           Status = 10007
	StatusDelay             Status = 10008
	StatusSame              Status = 10009
	StatusLocked            Status = 10012
	StatusGrace             Status = 10013
	StatusFHEXpired         Status = 10014
	StatusShareDenied       Status = 10015
	StatusWrongSec          Status = 10016
	StatusClidInUse         Status = 10017
	StatusResource          Status = 10018
	StatusMoved             Status = 10019
	StatusNoFileHandle      Status = 10020
	StatusMinorVersMismatch Status = 10021
	StatusStaleClientID     Status = 10022
	StatusStaleStateID      Status = 10023
	StatusOldStateID        Status = 10024
	StatusBadStateID        Status = 10025
	StatusBadSeqID          Status = 10026
	StatusNotSame           Status = 10027
	StatusLockRange         Status = 10028
	StatusSymLink           Status = 10029
	StatusRestoreFH         Status = 10030
	StatusLeaseMoved        Status = 10031
	StatusAttrNotSupp       Status = 10032
	StatusNoGrace           Status = 10033
	StatusReclaimBad        Status = 10034
	StatusReclaimConflict   Status = 10035
	StatusBadXDR            Status = 10036
	StatusLocksHeld         Status = 10037
	StatusOpenMode          Status = 10038
	StatusBadOwner          Status = 10039
	StatusBadChar           Status = 10040
	StatusBadName           Status = 10041
	StatusBadRange          Status = 10042
	StatusLockNotSupp       Status = 10043
	StatusOpIllegal         Status = 10044
	StatusDeadlock          Status = 10045
	StatusFileOpen          Status = 10046
	StatusAdminRevoked      Status = 10047
	StatusCBPathDown        Status = 10048
	StatusBadIOMode         Status = 10049
	StatusBadLayout         Status = 10050
	StatusBadSessionDigest  Status = 10051
	StatusBadSession        Status = 10052
	StatusBadSlot           Status = 10053
	StatusDenied            Status = 10054
	StatusExpired           Status = 10055
	StatusLayoutTryLater    Status = 10056
	StatusLayoutUnavailable Status = 10057
	StatusUnknownLayoutType Status = 10058
	StatusTooManyOps        Status = 10059
	StatusOpNotInSession    Status = 10060
	StatusRecallConflict    Status = 10061
)

// String returns a stable symbolic name for common NFS status values.
func (s Status) String() string {
	switch s {
	case StatusOK:
		return "NFS4_OK"
	case StatusNoEnt:
		return "NFS4ERR_NOENT"
	case StatusAccess:
		return "NFS4ERR_ACCESS"
	case StatusExist:
		return "NFS4ERR_EXIST"
	case StatusInval:
		return "NFS4ERR_INVAL"
	case StatusStale:
		return "NFS4ERR_STALE"
	case StatusBadHandle:
		return "NFS4ERR_BADHANDLE"
	case StatusNotSupp:
		return "NFS4ERR_NOTSUPP"
	case StatusBadXDR:
		return "NFS4ERR_BADXDR"
	case StatusOpIllegal:
		return "NFS4ERR_OP_ILLEGAL"
	case StatusBadIOMode:
		return "NFS4ERR_BADIOMODE"
	case StatusBadLayout:
		return "NFS4ERR_BADLAYOUT"
	case StatusLayoutTryLater:
		return "NFS4ERR_LAYOUTTRYLATER"
	case StatusUnknownLayoutType:
		return "NFS4ERR_UNKNOWN_LAYOUTTYPE"
	case StatusTooManyOps:
		return "NFS4ERR_TOO_MANY_OPS"
	default:
		return fmt.Sprintf("NFS4_STATUS(%d)", uint32(s))
	}
}

// FileHandle is nfs_fh4, a variable opaque handle with a protocol maximum size.
type FileHandle []byte

// DecodeFileHandle reads a bounded nfs_fh4. The returned slice aliases r.Data.
func DecodeFileHandle(r *xdr.Reader) (FileHandle, error) {
	handle, err := r.ReadOpaque()
	if err != nil {
		return nil, fmt.Errorf("decode file handle: %w", err)
	}
	if len(handle) > MaxFileHandleSize {
		return nil, fmt.Errorf("file handle length %d exceeds %d: %w", len(handle), MaxFileHandleSize, xdr.ErrLength)
	}
	return FileHandle(handle), nil
}

// EncodeXDR writes nfs_fh4.
func (h FileHandle) EncodeXDR(w *xdr.Writer) error {
	if len(h) > MaxFileHandleSize {
		return fmt.Errorf("file handle length %d exceeds %d: %w", len(h), MaxFileHandleSize, xdr.ErrLength)
	}
	return w.WriteOpaque(h)
}

// StableHow is stable_how4.
type StableHow uint32

const (
	StableUnstable StableHow = 0
	StableDataSync StableHow = 1
	StableFileSync StableHow = 2
)

// Valid reports whether the stable commitment discriminator is canonical.
func (s StableHow) Valid() bool { return s <= StableFileSync }

// FileType is nfs_ftype4.
type FileType uint32

const (
	FileTypeRegular   FileType = 1
	FileTypeDirectory FileType = 2
	FileTypeBlock     FileType = 3
	FileTypeChar      FileType = 4
	FileTypeLink      FileType = 5
	FileTypeSocket    FileType = 6
	FileTypeFIFO      FileType = 7
)

// Valid reports whether the file type discriminator is assigned.
func (t FileType) Valid() bool { return t >= FileTypeRegular && t <= FileTypeFIFO }
