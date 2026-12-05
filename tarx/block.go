package tarx

import (
	"bytes"
	"fmt"
	"io"
	"strconv"
)

// BlockSize is the fixed POSIX tar block size.
const BlockSize = 512

// PAX record and sparse map blocks are also aligned to BlockSize.

// TypeFlag identifies the kind of a tar member.
type TypeFlag byte

const (
	TypeRegular     TypeFlag = '0'
	TypeRegularV7   TypeFlag = 0
	TypeLink        TypeFlag = '1'
	TypeSymlink     TypeFlag = '2'
	TypeCharDevice  TypeFlag = '3'
	TypeBlockDevice TypeFlag = '4'
	TypeDirectory   TypeFlag = '5'
	TypeFIFO        TypeFlag = '6'
	TypeContiguous  TypeFlag = '7'
	TypePAXExtended TypeFlag = 'x'
	TypePAXGlobal   TypeFlag = 'g'
	TypeGNULongName TypeFlag = 'L'
	TypeGNULongLink TypeFlag = 'K'
	TypeGNUSparse   TypeFlag = 'S'
)

// Field offsets and lengths in a USTAR header block.
const (
	offName      = 0
	lenName      = 100
	offMode      = 100
	lenMode      = 8
	offUID       = 108
	lenUID       = 8
	offGID       = 116
	lenGID       = 8
	offSize      = 124
	lenSize      = 12
	offMTime     = 136
	lenMTime     = 12
	offChecksum  = 148
	lenChecksum  = 8
	offTypeFlag  = 156
	lenTypeFlag  = 1
	offLinkName  = 157
	lenLinkName  = 100
	offMagic     = 257
	lenMagic     = 6
	offVersion   = 263
	lenVersion   = 2
	offUname     = 265
	lenUname     = 32
	offGname     = 297
	lenGname     = 32
	offDevMajor  = 329
	lenDevMajor  = 8
	offDevMinor  = 337
	lenDevMinor  = 8
	offPrefix    = 345
	lenPrefix    = 155
	ustarMagic   = "ustar\x00"
	ustarVersion = "00"
)

const maxInt64 = int64(1<<63 - 1)

// rawHeader is the decoded fixed USTAR portion before PAX overlay.
type rawHeader struct {
	Name       string
	Mode       int64
	UID        int64
	GID        int64
	Size       int64
	ModTime    int64
	Checksum   int64
	Typeflag   TypeFlag
	LinkName   string
	Uname      string
	Gname      string
	DevMajor   int64
	DevMinor   int64
	Prefix     string
	ChecksumOK bool
}

func alignBlock(n int64) int64 {
	if n <= 0 {
		return 0
	}
	return ((n + BlockSize - 1) / BlockSize) * BlockSize
}

func readBlock(r io.Reader) ([]byte, error) {
	block := make([]byte, BlockSize)
	n, err := io.ReadFull(r, block)
	if err == io.EOF && n == 0 {
		return nil, io.EOF
	}
	if err != nil {
		if err == io.ErrUnexpectedEOF || err == io.EOF {
			return block[:n], fmt.Errorf("%w: incomplete 512-byte header block", ErrTruncated)
		}
		return nil, err
	}
	return block, nil
}

func isZeroBlock(block []byte) bool {
	for _, b := range block {
		if b != 0 {
			return false
		}
	}
	return true
}

func decodeNumber(field []byte) (int64, error) {
	if len(field) == 0 {
		return 0, nil
	}
	if field[0]&0x80 != 0 {
		return decodeBase256(field)
	}
	trimmed := bytes.Trim(field, " \x00")
	if len(trimmed) == 0 {
		return 0, nil
	}
	value, err := strconv.ParseUint(string(trimmed), 8, 64)
	if err != nil {
		return 0, fmt.Errorf("%w: invalid octal number %q", ErrInvalidHeader, trimmed)
	}
	if value > uint64(maxInt64) {
		return 0, fmt.Errorf("%w: numeric field overflows int64", ErrInvalidHeader)
	}
	return int64(value), nil
}

// decodeBase256 implements GNU tar's binary numeric extension. The high bit is
// the format marker/sign bit; the remaining bytes are big-endian two's
// complement data.
func decodeBase256(field []byte) (int64, error) {
	invert := byte(0)
	if field[0]&0x40 != 0 {
		invert = 0xff
	}
	var value uint64
	for i, c := range field {
		c ^= invert
		if i == 0 {
			c &= 0x7f
		}
		if value>>(64-8) != 0 {
			return 0, fmt.Errorf("%w: Base-256 number overflows uint64", ErrInvalidHeader)
		}
		value = value<<8 | uint64(c)
	}
	if value > uint64(maxInt64) {
		return 0, fmt.Errorf("%w: Base-256 number overflows int64", ErrInvalidHeader)
	}
	if invert == 0xff {
		return ^int64(value), nil
	}
	return int64(value), nil
}

func checksumSums(block []byte) (unsigned, signed int64) {
	for i, b := range block {
		if i >= offChecksum && i < offChecksum+lenChecksum {
			continue
		}
		unsigned += int64(b)
		if b >= 0x80 {
			signed += int64(b) - 256
		} else {
			signed += int64(b)
		}
	}
	const spaces = int64(lenChecksum) * ' '
	return unsigned + spaces, signed + spaces
}

func verifyChecksum(block []byte) error {
	stored, err := decodeNumber(block[offChecksum : offChecksum+lenChecksum])
	if err != nil {
		return fmt.Errorf("%w: checksum: %v", ErrChecksum, err)
	}
	unsigned, signed := checksumSums(block)
	if stored == unsigned || stored == signed {
		return nil
	}
	return fmt.Errorf("%w: stored=%o unsigned=%o signed=%o", ErrChecksum, stored, unsigned, signed)
}

func parseHeaderBlock(block []byte) (*rawHeader, error) {
	if len(block) != BlockSize {
		return nil, fmt.Errorf("%w: header block has length %d", ErrInvalidHeader, len(block))
	}
	h := &rawHeader{
		Name:     cString(block[offName : offName+lenName]),
		LinkName: cString(block[offLinkName : offLinkName+lenLinkName]),
		Uname:    cString(block[offUname : offUname+lenUname]),
		Gname:    cString(block[offGname : offGname+lenGname]),
		Prefix:   cString(block[offPrefix : offPrefix+lenPrefix]),
		Typeflag: TypeFlag(block[offTypeFlag]),
	}
	var err error
	if h.Mode, err = decodeNumber(block[offMode : offMode+lenMode]); err != nil {
		return nil, err
	}
	if h.UID, err = decodeNumber(block[offUID : offUID+lenUID]); err != nil {
		return nil, err
	}
	if h.GID, err = decodeNumber(block[offGID : offGID+lenGID]); err != nil {
		return nil, err
	}
	if h.Size, err = decodeNumber(block[offSize : offSize+lenSize]); err != nil {
		return nil, err
	}
	if h.ModTime, err = decodeNumber(block[offMTime : offMTime+lenMTime]); err != nil {
		return nil, err
	}
	if h.Checksum, err = decodeNumber(block[offChecksum : offChecksum+lenChecksum]); err != nil {
		return nil, err
	}
	if h.DevMajor, err = decodeNumber(block[offDevMajor : offDevMajor+lenDevMajor]); err != nil {
		return nil, err
	}
	if h.DevMinor, err = decodeNumber(block[offDevMinor : offDevMinor+lenDevMinor]); err != nil {
		return nil, err
	}
	if string(block[offMagic:offMagic+lenMagic]) != ustarMagic {
		return nil, fmt.Errorf("%w: missing ustar magic", ErrInvalidHeader)
	}
	if string(block[offVersion:offVersion+lenVersion]) != ustarVersion {
		return nil, fmt.Errorf("%w: unsupported ustar version %q", ErrInvalidHeader, block[offVersion:offVersion+lenVersion])
	}
	if err := verifyChecksum(block); err != nil {
		return nil, err
	}
	h.ChecksumOK = true
	if h.Prefix != "" && h.Name != "" {
		h.Name = h.Prefix + "/" + h.Name
	}
	return h, nil
}

func cString(field []byte) string {
	if i := bytes.IndexByte(field, 0); i >= 0 {
		return string(field[:i])
	}
	return string(field)
}

func putCString(field []byte, value string) bool {
	raw := []byte(value)
	if len(raw) > len(field) {
		return false
	}
	copy(field, raw)
	if len(raw) < len(field) {
		field[len(raw)] = 0
	}
	return true
}

func putCStringTruncated(field []byte, value string) {
	raw := []byte(value)
	if len(raw) >= len(field) {
		copy(field, raw[:len(field)])
		return
	}
	copy(field, raw)
	field[len(raw)] = 0
}

func formatOctal(field []byte, value int64) bool {
	if value < 0 {
		return false
	}
	digits := strconv.FormatInt(value, 8)
	if len(digits) > len(field)-1 {
		return false
	}
	for i := range field {
		field[i] = 0
	}
	start := len(field) - 1 - len(digits)
	for i := 0; i < start; i++ {
		field[i] = '0'
	}
	copy(field[start:len(field)-1], digits)
	field[len(field)-1] = 0
	return true
}

func formatBase256(field []byte, value int64) bool {
	bits := uint(len(field)-1) * 8
	if len(field) < 9 && (value < -int64(1)<<bits || value >= int64(1)<<bits) {
		return false
	}
	for i := len(field) - 1; i >= 0; i-- {
		field[i] = byte(value)
		value >>= 8
	}
	field[0] |= 0x80
	return true
}

func putNumber(field []byte, value int64) error {
	if formatOctal(field, value) {
		return nil
	}
	if formatBase256(field, value) {
		return nil
	}
	return fmt.Errorf("%w: value %d does not fit %d-byte numeric field", ErrFieldTooLong, value, len(field))
}

func fillUSTARName(block []byte, name string) {
	raw := []byte(name)
	if len(raw) <= lenName {
		putCString(block[offName:offName+lenName], name)
		return
	}
	for slash := len(raw) - 1; slash >= 0; slash-- {
		if raw[slash] != '/' {
			continue
		}
		prefix := raw[:slash]
		base := raw[slash+1:]
		if len(prefix) <= lenPrefix && len(base) <= lenName {
			putCString(block[offPrefix:offPrefix+lenPrefix], string(prefix))
			putCString(block[offName:offName+lenName], string(base))
			return
		}
	}
	putCStringTruncated(block[offName:offName+lenName], name)
}

// encodeUSTARBlock serializes a header. The caller supplies the exact data
// size carried by this physical header. Long PAX-overridden fields are
// truncated in the fixed fields; PAX records carry the complete values.
func encodeUSTARBlock(h *Header, physicalSize int64) ([]byte, error) {
	block := make([]byte, BlockSize)
	fillUSTARName(block, h.Name)
	if !putCString(block[offLinkName:offLinkName+lenLinkName], h.LinkName) {
		putCStringTruncated(block[offLinkName:offLinkName+lenLinkName], h.LinkName)
	}
	if !putCString(block[offUname:offUname+lenUname], h.UserName) {
		putCStringTruncated(block[offUname:offUname+lenUname], h.UserName)
	}
	if !putCString(block[offGname:offGname+lenGname], h.GroupName) {
		putCStringTruncated(block[offGname:offGname+lenGname], h.GroupName)
	}

	mode := h.Mode & 0o7777
	if err := putNumber(block[offMode:offMode+lenMode], mode); err != nil {
		return nil, err
	}
	if err := putNumber(block[offUID:offUID+lenUID], int64(h.UID)); err != nil {
		return nil, err
	}
	if err := putNumber(block[offGID:offGID+lenGID], int64(h.GID)); err != nil {
		return nil, err
	}
	if err := putNumber(block[offSize:offSize+lenSize], physicalSize); err != nil {
		return nil, err
	}
	mtime := int64(0)
	if !h.ModTime.IsZero() {
		mtime = h.ModTime.Unix()
	}
	if err := putNumber(block[offMTime:offMTime+lenMTime], mtime); err != nil {
		return nil, err
	}
	if err := putNumber(block[offDevMajor:offDevMajor+lenDevMajor], h.DevMajor); err != nil {
		return nil, err
	}
	if err := putNumber(block[offDevMinor:offDevMinor+lenDevMinor], h.DevMinor); err != nil {
		return nil, err
	}
	block[offTypeFlag] = byte(h.Typeflag)
	copy(block[offMagic:offMagic+lenMagic], ustarMagic)
	copy(block[offVersion:offVersion+lenVersion], ustarVersion)

	// Checksums are calculated with the eight checksum bytes as spaces.
	for i := offChecksum; i < offChecksum+lenChecksum; i++ {
		block[i] = ' '
	}
	unsigned, _ := checksumSums(block)
	checksumText := strconv.FormatInt(unsigned, 8)
	if len(checksumText) > 6 {
		return nil, fmt.Errorf("%w: checksum %s does not fit", ErrFieldTooLong, checksumText)
	}
	for i := 0; i < 6-len(checksumText); i++ {
		block[offChecksum+i] = '0'
	}
	copy(block[offChecksum+6-len(checksumText):offChecksum+6], checksumText)
	block[offChecksum+6] = 0
	block[offChecksum+7] = ' '
	return block, nil
}

func writeFull(w io.Writer, p []byte) error {
	for len(p) > 0 {
		n, err := w.Write(p)
		if err != nil {
			return err
		}
		if n <= 0 {
			return io.ErrShortWrite
		}
		p = p[n:]
	}
	return nil
}

func writeZeroPadding(w io.Writer, size int64) error {
	padding := alignBlock(size) - size
	if padding <= 0 {
		return nil
	}
	return writeFull(w, make([]byte, padding))
}
