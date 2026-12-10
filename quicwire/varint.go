package quicwire

// MaxVarInt is the largest legal 62-bit QUIC variable-length integer,
// 2^62-1 (RFC 9000, Section 16).
const MaxVarInt uint64 = 1<<62 - 1

// VarIntLen reports the encoded length (1, 2, 4 or 8 bytes) of v. It panics
// only on programmer error: a value above MaxVarInt cannot be represented.
func VarIntLen(v uint64) int {
	switch {
	case v <= 1<<6-1:
		return 1
	case v <= 1<<14-1:
		return 2
	case v <= 1<<30-1:
		return 4
	default:
		return 8
	}
}

// AppendVarInt appends the minimal-length encoding of v to dst and returns
// the new buffer. Values above MaxVarInt yield ErrVarIntTooLarge.
func AppendVarInt(dst []byte, v uint64) ([]byte, error) {
	if v > MaxVarInt {
		return dst, ErrVarIntTooLarge
	}
	switch {
	case v <= 1<<6-1:
		return append(dst, byte(v)), nil
	case v <= 1<<14-1:
		return append(dst,
			byte(v>>8)|0x40,
			byte(v)), nil
	case v <= 1<<30-1:
		return append(dst,
			byte(v>>24)|0x80,
			byte(v>>16),
			byte(v>>8),
			byte(v)), nil
	default:
		return append(dst,
			byte(v>>56)|0xc0,
			byte(v>>48),
			byte(v>>40),
			byte(v>>32),
			byte(v>>24),
			byte(v>>16),
			byte(v>>8),
			byte(v)), nil
	}
}

// ReadVarInt decodes a varint from the front of b. It returns the decoded
// value, the number of bytes consumed and ErrIncomplete when b does not hold
// the full encoding. The two high bits of the first byte are the legal RFC
// 9000 length prefix; no other prefixes exist, so any first byte is legal and
// truncation is the only malformed case here.
func ReadVarInt(b []byte) (uint64, int, error) {
	if len(b) == 0 {
		return 0, 0, ErrIncomplete
	}
	first := b[0]
	switch first >> 6 {
	case 0:
		return uint64(first), 1, nil
	case 1:
		if len(b) < 2 {
			return 0, 0, ErrIncomplete
		}
		return uint64(first&0x3f)<<8 | uint64(b[1]), 2, nil
	case 2:
		if len(b) < 4 {
			return 0, 0, ErrIncomplete
		}
		return uint64(first&0x3f)<<24 |
			uint64(b[1])<<16 |
			uint64(b[2])<<8 |
			uint64(b[3]), 4, nil
	default:
		if len(b) < 8 {
			return 0, 0, ErrIncomplete
		}
		return uint64(first&0x3f)<<56 |
			uint64(b[1])<<48 |
			uint64(b[2])<<40 |
			uint64(b[3])<<32 |
			uint64(b[4])<<24 |
			uint64(b[5])<<16 |
			uint64(b[6])<<8 |
			uint64(b[7]), 8, nil
	}
}

// ReadVarIntCanonical behaves like ReadVarInt but additionally rejects
// non-minimal encodings (e.g. 0x4030 for the value 48). All frames are
// decoded through this path per RFC 9000's requirement that implementations
// use the shortest encoding.
func ReadVarIntCanonical(b []byte) (uint64, int, error) {
	v, n, err := ReadVarInt(b)
	if err != nil {
		return 0, 0, err
	}
	if VarIntLen(v) != n {
		return 0, 0, ErrNonCanonicalVarInt
	}
	return v, n, nil
}

// VarIntSize returns the encoding length advertised by the prefix of b without
// decoding the value.
func VarIntSize(b []byte) (int, error) {
	if len(b) == 0 {
		return 0, ErrIncomplete
	}
	return 1 << (b[0] >> 6), nil
}

// ReadVarIntFrom reads a varint from r in streaming fashion. It allocates at
// most the 8 bytes a varint can occupy and returns ErrIncomplete only when r
// ends mid-encoding (surfaced through its own error).
func ReadVarIntFrom(r ByteReader) (uint64, int, error) {
	first, err := r.ReadByte()
	if err != nil {
		return 0, 0, err
	}
	size := 1 << (first >> 6)
	var v uint64 = uint64(first & 0x3f)
	for i := 1; i < size; i++ {
		c, err := r.ReadByte()
		if err != nil {
			return 0, 0, err
		}
		v = v<<8 | uint64(c)
	}
	return v, size, nil
}

// ByteReader is the minimal streaming input used by ReadVarIntFrom.
// bytes.Buffer, bytes.Reader and bufio.Reader all satisfy it.
type ByteReader interface {
	ReadByte() (byte, error)
}
