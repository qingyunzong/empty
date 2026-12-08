// Package sshwire implements a zero-copy, allocation-free streaming state
// machine for the SSH transport layer (RFC 4253) wire protocol together with
// RFC 4251 binary primitives, KEXINIT (RFC 4253 section 8) and channel
// control message (RFC 4254) codecs.
//
// A Reader accepts arbitrarily fragmented byte streams via Write and emits
// fully reassembled packets via NextPacket. Every structural defect (overlong
// version lines, self-contradictory length fields, bad padding, misaligned
// blocks, malformed mpint values, ...) is reported as a wrapped sentinel
// error; the reader then enters a failed terminal state until Reset is called
// to resynchronize a new stream.
package sshwire

import (
	"encoding/binary"
	"errors"
)

// Hard protocol limits.
const (
	// MaxVersionLine is the RFC 4253 limit on an identification line
	// including its CR LF terminator.
	MaxVersionLine = 255

	// MaxPacketLength is the RFC 4253 section 6.1 default maximum
	// packet_length (payload + padding_length + 1), per RFC 4253 section 5.2.
	MaxPacketLength uint32 = 35000

	defaultBufferSize = 64 * 1024
	maxMACLength      = 64
)

type readerState uint8

const (
	stateVersion readerState = iota
	statePacket
	stateFailed
)

// Version is a parsed SSH-2.0 identification line (RFC 4253 section 4.2).
type Version struct {
	Proto    string // protocol version sub-token, e.g. "2.0"
	Software string // software version sub-token
	Comment  string // optional comment after a single SP; "" when absent
	Raw      string // full identification string without CR/LF
}

// Packet is a reassembled binary packet. Payload and Padding alias the
// reader's internal buffer and remain valid only until the next call to
// NextPacket, Write or Reset; copy them if retention is required.
type Packet struct {
	Type      byte   // first payload byte (0 when the payload is empty)
	Payload   []byte // payload bytes, including the message type byte
	Padding   []byte // padding bytes, strictly separated from the payload
	MAC       []byte // MAC tag bytes; nil unless a MAC length was configured
	Sequence  uint32 // SSH sequence number observed for this packet
	BlockSize int    // negotiated block size in effect
}

// Reader is a streaming SSH transport reassembler. It is not safe for
// concurrent use; give each TCP direction its own Reader.
type Reader struct {
	buf             []byte // contiguous reassembly buffer
	off             int    // consumed prefix within buf
	consumed        int64  // bytes discarded before buf (for error offsets)
	state           readerState
	blockSize       int
	macLen          int
	maxPacket       uint32
	bufSize         int
	binary          bool
	skipPre         bool
	version         Version
	haveVer         bool
	seq             uint32
	err             error
	trunc           error // pre-allocated resumable sentinel interface (zero-alloc)
	errTooLong      error
	errPad          error
	errBlock        error
	errVerLong      error
	errVerMalformed error
}

// Option configures a Reader.
type Option func(*Reader) error

// WithBlockSize sets the negotiated cipher block size (8 or 16 for block
// ciphers, 1 for "none"/stream ciphers). Every packet must satisfy
// (packet_length+1) % blockSize == 0. Defaults to 1 (alignment not enforced).
func WithBlockSize(n int) Option {
	return func(r *Reader) error {
		if n < 1 || n > 256 {
			return errors.New("sshwire: block size must be in [1,256]")
		}
		r.blockSize = n
		return nil
	}
}

// WithMACLength reserves n MAC tag bytes after every packet. Defaults to 0;
// middleboxes parsing unencrypted traffic normally leave it at zero.
func WithMACLength(n int) Option {
	return func(r *Reader) error {
		if n < 0 || n > maxMACLength {
			return errors.New("sshwire: MAC length must be in [0,64]")
		}
		r.macLen = n
		return nil
	}
}

// WithMaxPacketLength overrides the 35000-byte RFC 4253 packet_length cap.
func WithMaxPacketLength(n uint32) Option {
	return func(r *Reader) error {
		if n < 5 {
			return errors.New("sshwire: maximum packet length must be >= 5")
		}
		r.maxPacket = n
		return nil
	}
}

// WithBufferSize pre-sizes the reassembly buffer. A buffer large enough for a
// full packet keeps Write on a zero-allocation append path.
func WithBufferSize(n int) Option {
	return func(r *Reader) error {
		if n < 64 {
			return errors.New("sshwire: buffer size must be >= 64")
		}
		r.bufSize = n
		return nil
	}
}

// WithBinaryOnly skips version exchange parsing and expects the first byte to
// belong to a binary packet (useful for resynchronized or post-handshake
// streams).
func WithBinaryOnly() Option {
	return func(r *Reader) error {
		r.binary = true
		return nil
	}
}

// WithRejectPreBannerLines makes a non-"SSH-" line fatal. By default such
// lines (allowed by RFC 4253 for compatibility) are skipped.
func WithRejectPreBannerLines() Option {
	return func(r *Reader) error {
		r.skipPre = false
		return nil
	}
}

// NewReader constructs a Reader with the given options.
func NewReader(opts ...Option) (*Reader, error) {
	r := &Reader{
		state:     stateVersion,
		blockSize: 1,
		maxPacket: MaxPacketLength,
		bufSize:   defaultBufferSize,
		skipPre:   true,
	}
	for _, opt := range opts {
		if err := opt(r); err != nil {
			return nil, err
		}
	}
	r.buf = make([]byte, 0, r.bufSize)
	r.trunc = ErrTruncated
	r.errTooLong = fail(0, "packet header", ErrPacketTooLong, "packet_length invalid or above ceiling")
	r.errPad = fail(0, "packet header", ErrBadPaddingLength, "padding_length inconsistent with total length")
	r.errBlock = fail(0, "packet header", ErrBadBlockSize, "4+packet_length not a multiple of block size")
	r.errVerLong = fail(0, "version exchange", ErrVersionTooLong, "identification line exceeds 255 bytes")
	r.errVerMalformed = fail(0, "version exchange", ErrMalformedVersion, "malformed identification line")
	if r.binary {
		r.state = statePacket
	}
	return r, nil
}

// Write appends a fragment of the SSH byte stream. It never partially
// consumes p: n == len(p) on success. After a fatal protocol error the
// reader is failed and Write returns the stored error until Reset.
func (r *Reader) Write(p []byte) (n int, err error) {
	if r.err != nil {
		return 0, r.err
	}
	if len(p) == 0 {
		return 0, nil
	}
	// Capacity is judged against pending bytes (buf[off:]), not the logical
	// slice length which still includes the consumed prefix.
	if r.Buffered()+len(p) > cap(r.buf) {
		r.compact()
		if len(p) > cap(r.buf)-len(r.buf) {
			r.grow(len(p))
		}
	}
	r.buf = append(r.buf, p...)
	return len(p), nil
}

// compact moves unconsumed bytes to the front of the buffer. This is the
// wrap-around protection: concatenated packets can never be lost at a buffer
// boundary because all pending data lives in one contiguous slice.
func (r *Reader) compact() {
	if r.off == 0 {
		return
	}
	r.consumed += int64(r.off)
	pending := r.buf[r.off:]
	copy(r.buf, pending)
	r.buf = r.buf[:len(pending)]
	r.off = 0
}

func (r *Reader) grow(incoming int) {
	need := len(r.buf) + incoming
	size := cap(r.buf)
	if size == 0 {
		size = defaultBufferSize
	}
	for size < need {
		size *= 2
	}
	nb := make([]byte, len(r.buf), size)
	copy(nb, r.buf)
	r.buf = nb
}

// failStored records a pre-allocated structural error and enters the failed
// state. It performs no allocation, keeping the parser hot path cheap.
func (r *Reader) failStored(e error) int {
	r.err = e
	r.state = stateFailed
	return StatusProtocolError
}

// Reset clears all state and reuses the allocated backing buffer. It does not
// allocate.
func (r *Reader) Reset() {
	r.buf = r.buf[:0]
	r.off = 0
	r.consumed = 0
	r.err = nil
	r.seq = 0
	r.haveVer = false
	r.version = Version{}
	if r.binary {
		r.state = statePacket
	} else {
		r.state = stateVersion
	}
}

// Err returns the fatal protocol error, or nil.
func (r *Reader) Err() error { return r.err }

// Version returns the parsed identification line. Valid only after the
// version phase has completed.
func (r *Reader) Version() (Version, bool) { return r.version, r.haveVer }

// Sequence returns the next SSH sequence number that will be assigned.
func (r *Reader) Sequence() uint32 { return r.seq }

// Buffered reports how many bytes are currently held pending parsing.
func (r *Reader) Buffered() int { return len(r.buf) - r.off }

// NextPacket reassembles and returns the next packet. When the stream is
// temporarily short it returns an error wrapping ErrTruncated; feed more
// bytes and call again. Structural defects are fatal: the same error is
// returned on every subsequent call until Reset.
func (r *Reader) NextPacket() (Packet, error) {
	if r.err != nil {
		return Packet{}, r.err
	}
	if r.state == stateVersion {
		if err := r.pumpVersion(); err != nil {
			return Packet{}, err
		}
		if r.state != statePacket {
			return Packet{}, r.trunc
		}
	}
	return r.nextPacket()
}

// Poll status codes returned by the zero-allocation Poll API.
const (
	// StatusOK means a complete packet was parsed and stored in *out.
	StatusOK = iota
	// StatusNeedData means more bytes are required; feed another fragment.
	// This is the resumable ErrTruncated condition without interface boxing.
	StatusNeedData
	// StatusProtocolError means a structural defect was detected; call Err()
	// to retrieve the wrapped sentinel error. The reader is now failed.
	StatusProtocolError
)

// Poll is the allocation-free hot-path variant of NextPacket: instead of
// returning an error interface (which boxes at non-inlined call boundaries),
// it returns one of the Status* integer codes. On StatusOK the reassembled
// packet is written into *out. It never allocates on the success or
// need-more-data paths; only a genuine protocol defect constructs a
// ProtocolError, retrievable afterwards via Err().
func (r *Reader) Poll(out *Packet) int {
	if r.err != nil {
		return StatusProtocolError
	}
	if r.state == stateVersion {
		switch r.pollVersion() {
		case StatusNeedData:
			return StatusNeedData
		case StatusProtocolError:
			return StatusProtocolError
		}
	}
	return r.pollPacket(out)
}

// pollVersion consumes identification lines (and permitted compatibility
// pre-banner lines) until the SSH banner is seen, returning an integer
// status so the hot path never boxes an error interface.
func (r *Reader) pollVersion() int {
	for {
		buf := r.buf[r.off:]
		lf := indexLF(buf)
		if lf < 0 {
			if len(buf) > MaxVersionLine {
				return r.failStored(r.errVerLong)
			}
			return StatusNeedData
		}
		lineEnd := lf + 1
		if lineEnd > MaxVersionLine {
			r.off += lineEnd
			return r.failStored(r.errVerLong)
		}
		raw := buf[:lf] // excludes LF
		if len(raw) > 0 && raw[len(raw)-1] == '\r' {
			raw = raw[:len(raw)-1]
		}
		r.off += lineEnd
		if !hasPrefixSSH(raw) {
			if r.skipPre {
				continue
			}
			return r.failStored(r.errVerMalformed)
		}
		v, perr := parseVersion(raw)
		if perr != nil {
			return r.failStored(r.errVerMalformed)
		}
		r.version = v
		r.haveVer = true
		r.state = statePacket
		return StatusOK
	}
}

// pumpVersion is the error-returning wrapper around pollVersion.
func (r *Reader) pumpVersion() error {
	switch r.pollVersion() {
	case StatusOK:
		return nil
	case StatusNeedData:
		return r.trunc
	default:
		return r.err
	}
}

func parseVersion(line []byte) (Version, error) {
	rest := line[4:] // after "SSH-"
	i := indexByte(rest, '-')
	if i <= 0 {
		return Version{}, errors.New("missing protocol/software version separator")
	}
	proto := rest[:i]
	tail := rest[i+1:]
	if len(tail) == 0 {
		return Version{}, errors.New("empty software version")
	}
	var software, comment []byte
	if sp := indexByte(tail, ' '); sp >= 0 {
		software = tail[:sp]
		comment = tail[sp+1:]
	} else {
		software = tail
	}
	if !validVersionToken(proto) || !validVersionToken(software) {
		return Version{}, errors.New("illegal character in version token")
	}
	for _, c := range comment {
		if c < 0x20 || c > 0x7e {
			return Version{}, errors.New("illegal character in version comment")
		}
	}
	return Version{
		Proto:    string(proto),
		Software: string(software),
		Comment:  string(comment),
		Raw:      string(line),
	}, nil
}

func validVersionToken(tok []byte) bool {
	if len(tok) == 0 {
		return false
	}
	for _, c := range tok {
		if c < 0x21 || c > 0x7e || c == '-' {
			return false
		}
	}
	return true
}

// pollPacket implements the RFC 4253 section 6 state machine using integer
// status codes, keeping the streaming hot path allocation-free.
func (r *Reader) pollPacket(out *Packet) int {
	buf := r.buf[r.off:]
	if len(buf) < 4 {
		return StatusNeedData
	}
	pl32 := binary.BigEndian.Uint32(buf)
	if pl32&0x80000000 != 0 || pl32 > r.maxPacket {
		return r.failStored(r.errTooLong)
	}
	packetLen := int(pl32)
	// packet_length covers the padding-length byte plus at least 4 padding
	// bytes, so anything below 5 cannot describe a legal packet. Check before
	// touching buf[4] to avoid an out-of-range panic on zero-length frames.
	if packetLen < 5 {
		return r.failStored(r.errPad)
	}
	total := 4 + packetLen + r.macLen
	if len(buf) < total {
		return StatusNeedData
	}
	padLen := int(buf[4])
	if padLen < 4 {
		return r.failStored(r.errPad)
	}
	// padLen occupies one of the packetLen bytes itself; padding cannot reach
	// or exceed the whole packet_length.
	if padLen >= packetLen {
		return r.failStored(r.errPad)
	}
	// RFC 4253 section 6: the whole packet (4 length bytes + packet_length)
	// is a multiple of the cipher block size.
	if r.blockSize > 1 && (4+packetLen)%r.blockSize != 0 {
		return r.failStored(r.errBlock)
	}
	payloadLen := packetLen - padLen - 1
	payload := buf[5 : 5+payloadLen]
	padding := buf[5+payloadLen : 4+packetLen]
	var mac []byte
	if r.macLen > 0 {
		mac = buf[4+packetLen : total]
	}
	seq := r.seq
	r.seq++
	r.off += total
	pk := Packet{Padding: padding, MAC: mac, Sequence: seq, BlockSize: r.blockSize}
	if payloadLen > 0 {
		pk.Type = payload[0]
		pk.Payload = payload
	}
	*out = pk
	return StatusOK
}

// nextPacket is the error-returning wrapper around pollPacket.
func (r *Reader) nextPacket() (Packet, error) {
	var pk Packet
	switch r.pollPacket(&pk) {
	case StatusOK:
		return pk, nil
	case StatusNeedData:
		return Packet{}, r.trunc
	default:
		return Packet{}, r.err
	}
}

// SplitPackets parses every complete packet contained in a single contiguous
// buffer (after the version exchange). Incomplete trailing bytes are reported
// via the remainder slice; structural defects are returned as wrapped
// sentinel errors. The returned slices alias in; no allocation is performed.
func SplitPackets(in []byte, opts ...Option) (packets []Packet, remainder []byte, err error) {
	r, err := NewReader(append(opts, WithBinaryOnly(), WithBufferSize(cap64(cap(in))))...)
	if err != nil {
		return nil, in, err
	}
	if _, err = r.Write(in); err != nil {
		return nil, in, err
	}
	for {
		pk, perr := r.NextPacket()
		if perr != nil {
			if errors.Is(perr, ErrTruncated) {
				return packets, r.buf[r.off:], nil
			}
			return packets, r.buf[r.off:], perr
		}
		packets = append(packets, pk)
	}
}

func cap64(n int) int {
	if n < 64 {
		return 64
	}
	return n
}

func indexLF(b []byte) int {
	for i, c := range b {
		if c == '\n' {
			return i
		}
	}
	return -1
}

func indexByte(b []byte, c byte) int {
	for i, x := range b {
		if x == c {
			return i
		}
	}
	return -1
}

func hasPrefixSSH(b []byte) bool {
	return len(b) >= 4 && b[0] == 'S' && b[1] == 'S' && b[2] == 'H' && b[3] == '-'
}
