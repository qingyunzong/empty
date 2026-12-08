package sshwire

import (
	"crypto/rand"
	"encoding/binary"
	"errors"
	"io"
	"math/big"
)

// AppendByte appends an SSH byte.
func AppendByte(b []byte, v byte) []byte { return append(b, v) }

// AppendBool appends an SSH boolean.
func AppendBool(b []byte, v bool) []byte {
	if v {
		return append(b, 1)
	}
	return append(b, 0)
}

// AppendUint32 appends a big-endian uint32.
func AppendUint32(b []byte, v uint32) []byte {
	var tmp [4]byte
	binary.BigEndian.PutUint32(tmp[:], v)
	return append(b, tmp[:]...)
}

// AppendUint64 appends a big-endian uint64.
func AppendUint64(b []byte, v uint64) []byte {
	var tmp [8]byte
	binary.BigEndian.PutUint64(tmp[:], v)
	return append(b, tmp[:]...)
}

// AppendString appends an RFC 4251 length-prefixed string (also used for
// opaque data and name-lists).
func AppendString(b, s []byte) []byte {
	b = AppendUint32(b, uint32(len(s)))
	return append(b, s...)
}

// AppendNameList appends a name-list.
func AppendNameList(b []byte, names [][]byte) []byte {
	total := 0
	for i, n := range names {
		total += len(n)
		if i > 0 {
			total++
		}
	}
	b = AppendUint32(b, uint32(total))
	for i, n := range names {
		if i > 0 {
			b = append(b, ',')
		}
		b = append(b, n...)
	}
	return b
}

// AppendMPInt appends the canonical RFC 4251 encoding of a signed magnitude.
// Negative values are encoded as two's complement; zero emits an empty
// payload (length zero).
func AppendMPInt(b []byte, mag []byte, negative bool) ([]byte, error) {
	if len(mag) == 0 {
		if negative {
			return nil, errors.New("sshwire: negative mpint needs non-empty magnitude")
		}
		return AppendUint32(b, 0), nil
	}
	// Canonicalize: drop superfluous leading zero bytes first so that a
	// non-minimal magnitude such as {0x00, 0x80} is handled correctly.
	for len(mag) > 1 && mag[0] == 0 {
		mag = mag[1:]
	}
	if mag[0] == 0 {
		// A zero magnitude is the canonical empty mpint, never negative.
		if negative {
			return nil, errors.New("sshwire: negative mpint needs a non-zero magnitude")
		}
		return AppendUint32(b, 0), nil
	}
	var raw []byte
	if !negative {
		if mag[0]&0x80 != 0 {
			raw = make([]byte, 0, len(mag)+1)
			raw = append(raw, 0x00)
			raw = append(raw, mag...)
		} else {
			raw = mag
		}
	} else {
		raw = twosComplement(mag)
	}
	return AppendString(b, raw), nil
}

func twosComplement(mag []byte) []byte {
	// Negate within the same width first; widen by a 0xff byte only when the
	// result loses its sign (magnitude was an exact 256^k boundary).
	n := len(mag)
	raw := make([]byte, n)
	copy(raw, mag)
	carry := byte(1)
	for i := n - 1; i >= 0; i-- {
		inv := ^raw[i]
		sum := inv + carry
		if carry != 0 && inv != 0xff {
			carry = 0
		}
		raw[i] = sum
	}
	if raw[0]&0x80 == 0 {
		raw = append([]byte{0xff}, raw...)
	}
	return raw
}

// AppendBigMPInt appends the canonical encoding of a big.Int.
func AppendBigMPInt(b []byte, v *big.Int) []byte {
	if v.Sign() == 0 {
		return AppendUint32(b, 0)
	}
	mag := v.Bytes() // absolute magnitude, minimal
	if v.Sign() > 0 {
		out, err := AppendMPInt(b, mag, false)
		if err != nil {
			panic(err)
		}
		return out
	}
	out, err := AppendMPInt(b, mag, true)
	if err != nil {
		panic(err)
	}
	return out
}

// Encoder builds RFC 4253 binary packets with correct random padding and
// cipher block alignment. A zero Encoder is ready to use; reuse one across
// packets to retain its scratch buffer.
type Encoder struct {
	blockSize int
	rng       io.Reader
	buf       []byte
}

// NewEncoder creates an Encoder. blockSize is the cipher block size (1 for
// "none"); rng may be nil to use crypto/rand.
func NewEncoder(blockSize int, rng io.Reader) (*Encoder, error) {
	if blockSize < 1 || blockSize > 256 {
		return nil, errors.New("sshwire: block size must be in [1,256]")
	}
	if rng == nil {
		rng = rand.Reader
	}
	return &Encoder{blockSize: blockSize, rng: rng}, nil
}

// BlockSize reports the configured block size.
func (e *Encoder) BlockSize() int { return e.blockSize }

// Packet encodes payload into one aligned binary packet, returning a slice
// aliasing the encoder's internal scratch (invalidated by the next call).
// payload must already include the SSH message type byte.
func (e *Encoder) Packet(payload []byte) ([]byte, error) {
	padLen, total, err := e.sizes(len(payload))
	if err != nil {
		return nil, err
	}
	e.buf = e.buf[:0]
	if cap(e.buf) < total {
		e.buf = make([]byte, 0, total)
	}
	e.buf = AppendUint32(e.buf, uint32(total-4))
	e.buf = append(e.buf, byte(padLen))
	e.buf = append(e.buf, payload...)
	padStart := len(e.buf)
	e.buf = append(e.buf, make([]byte, padLen)...)
	if _, err := io.ReadFull(e.rng, e.buf[padStart:]); err != nil {
		return nil, err
	}
	return e.buf, nil
}

// EncodePacket is the allocation-returning standalone variant: it appends a
// fully formed packet to dst (allocating only when dst needs to grow).
func EncodePacket(dst, payload []byte, blockSize int, rng io.Reader) ([]byte, error) {
	if blockSize < 1 || blockSize > 256 {
		return nil, errors.New("sshwire: block size must be in [1,256]")
	}
	if rng == nil {
		rng = rand.Reader
	}
	padLen, total, err := packetSizes(len(payload), blockSize)
	if err != nil {
		return nil, err
	}
	start := len(dst)
	if cap(dst)-start < total {
		nb := make([]byte, start, start+total)
		copy(nb, dst)
		dst = nb
	}
	dst = AppendUint32(dst, uint32(total-4))
	dst = append(dst, byte(padLen))
	dst = append(dst, payload...)
	padStart := len(dst)
	dst = append(dst, make([]byte, padLen)...)
	if _, err := io.ReadFull(rng, dst[padStart:]); err != nil {
		return nil, err
	}
	return dst, nil
}

func (e *Encoder) sizes(payloadLen int) (padLen, total int, err error) {
	return packetSizes(payloadLen, e.blockSize)
}

func packetSizes(payloadLen, blockSize int) (padLen, total int, err error) {
	if payloadLen < 0 {
		return 0, 0, errors.New("sshwire: negative payload length")
	}
	if uint32(payloadLen) > MaxPacketLength {
		return 0, 0, ErrPacketTooLong
	}
	// 4 length bytes + 1 padding-length byte + payload + padding must be a
	// multiple of blockSize; padding is at least 4.
	padLen = 4
	// RFC 4253 section 6: (4 + packet_length) is a multiple of blockSize,
	// where packet_length is 1+payloadLen+padLen.
	for (4+1+payloadLen+padLen)%blockSize != 0 {
		padLen++
	}
	total = 4 + 1 + payloadLen + padLen
	if uint32(total-4) > MaxPacketLength {
		return 0, 0, ErrPacketTooLong
	}
	return padLen, total, nil
}
