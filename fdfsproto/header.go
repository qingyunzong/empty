package fdfsproto

import (
	"encoding/binary"
	"errors"
	"fmt"
)

// Protocol geometry.
const (
	// HeaderSize is the fixed FastDFS header: 8-byte big-endian pkg_len,
	// 1-byte cmd, 1-byte status.
	HeaderSize = 10

	// MaxPkgLen is the hard upper bound for a single frame body. Any
	// pkg_len above this is rejected before allocation, which keeps a
	// hostile peer from inducing multi-gigabyte preallocation.
	MaxPkgLen = 16 << 20 // 16 MiB
)

// Decode/encode errors. All are wrapped with context; use errors.Is.
var (
	ErrPkgLenNegative = errors.New("fdfsproto: negative pkg_len")
	ErrFrameTooLarge  = errors.New("fdfsproto: pkg_len exceeds 16 MiB frame cap")
	ErrBodyTooShort   = errors.New("fdfsproto: pkg_len smaller than fixed header required by command")
)

// FastDFS command codes (subset relevant to a gateway; extend as needed).
const (
	CmdUploadFile         = 11
	CmdDeleteFile         = 12
	CmdSetMetaData        = 13
	CmdDownloadFile       = 14
	CmdGetMetaData        = 15
	CmdUploadSlaveFile    = 21
	CmdQueryFileInfo      = 22
	CmdUploadAppenderFile = 23
	CmdAppendFile         = 24
	CmdModifyFile         = 34
	CmdTruncateFile       = 36

	CmdResp                      = 100
	CmdQueryStoreWithoutGroupOne = 101
	CmdQueryFetchOne             = 102
	CmdQueryUpdate               = 103
	CmdQueryStoreWithGroupOne    = 104
	CmdQueryFetchAll             = 105
	CmdQueryStoreWithoutGroupAll = 106
	CmdQueryStoreWithGroupAll    = 107
)

// Header is a decoded FastDFS frame header. PkgLen is the body length only;
// the header itself is not included.
type Header struct {
	PkgLen int64
	Cmd    byte
	Status byte
}

// FrameLen returns the total on-wire size of the frame, header included.
func (h Header) FrameLen() int64 { return HeaderSize + h.PkgLen }

// AppendTo appends the 10-byte wire encoding of h to dst.
func (h Header) AppendTo(dst []byte) []byte {
	var b [HeaderSize]byte
	binary.BigEndian.PutUint64(b[:8], uint64(h.PkgLen))
	b[8] = h.Cmd
	b[9] = h.Status
	return append(dst, b[:]...)
}

// ParseHeader decodes and validates the fixed header at the start of b,
// which must be at least HeaderSize bytes long. A pkg_len with the high bit
// set is reported as ErrPkgLenNegative; a pkg_len above MaxPkgLen as
// ErrFrameTooLarge. No allocation proportional to pkg_len has happened yet.
func ParseHeader(b []byte) (Header, error) {
	raw := binary.BigEndian.Uint64(b)
	if raw > MaxPkgLen {
		if int64(raw) < 0 {
			return Header{}, fmt.Errorf("%w: %d", ErrPkgLenNegative, int64(raw))
		}
		return Header{}, fmt.Errorf("%w: %d", ErrFrameTooLarge, raw)
	}
	return Header{PkgLen: int64(raw), Cmd: b[8], Status: b[9]}, nil
}

// MinBodyLen returns the conservative minimum body size implied by the
// fixed-length path header of cmd (0 when the command has no fixed prefix
// or is unknown). A frame whose pkg_len is smaller can never carry a valid
// fixed header and is rejected with ErrBodyTooShort.
func MinBodyLen(cmd byte) int64 {
	switch cmd {
	case CmdUploadFile, CmdUploadAppenderFile:
		// store_path_index(1) + file_size(8)
		return 9
	case CmdUploadSlaveFile:
		// master_filename_len(8) + file_size(8) + prefix_name(16)
		return 32
	case CmdDeleteFile, CmdGetMetaData, CmdQueryFileInfo, CmdAppendFile,
		CmdQueryFetchOne, CmdQueryUpdate:
		// group_name(16) + filename(>=1)
		return 17
	case CmdSetMetaData:
		// filename_len(8) + meta_data_bytes(8) + group_name(16)
		return 32
	case CmdDownloadFile, CmdModifyFile:
		// file_offset(8) + download_bytes(8) + group_name(16)
		return 32
	case CmdTruncateFile:
		// file_size(8) + group_name(16) + filename(>=1)
		return 25
	case CmdQueryStoreWithGroupOne, CmdQueryStoreWithGroupAll:
		// group_name(16)
		return 16
	default:
		return 0
	}
}

// AppendFrame appends a complete frame (header + body) to dst. It fails
// with ErrFrameTooLarge when body exceeds MaxPkgLen and with ErrBodyTooShort
// when body is smaller than the fixed header required by cmd.
func AppendFrame(dst []byte, cmd, status byte, body []byte) ([]byte, error) {
	if len(body) > MaxPkgLen {
		return nil, fmt.Errorf("%w: %d", ErrFrameTooLarge, len(body))
	}
	if min := MinBodyLen(cmd); int64(len(body)) < min {
		return nil, fmt.Errorf("%w: cmd=%d body=%d min=%d", ErrBodyTooShort, cmd, len(body), min)
	}
	dst = Header{PkgLen: int64(len(body)), Cmd: cmd, Status: status}.AppendTo(dst)
	return append(dst, body...), nil
}
