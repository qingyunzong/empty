package prefixrt

import (
	"encoding/binary"
	"errors"
	"hash/crc32"
	"io"
	"time"
)

const (
	recMarker byte = iota + 1
	recUpsert
	recBatch
)

var crcTable = crc32.MakeTable(crc32.IEEE)

var (
	errCorrupt = errors.New("prefixrt: corrupt record")
	errShort   = errors.New("prefixrt: short buffer")
)

func putU16(b []byte, v uint16) { binary.BigEndian.PutUint16(b, v) }
func putU32(b []byte, v uint32) { binary.BigEndian.PutUint32(b, v) }
func putU64(b []byte, v uint64) { binary.BigEndian.PutUint64(b, v) }

func readU16(b []byte) (uint16, []byte, error) {
	if len(b) < 2 {
		return 0, nil, errShort
	}
	return binary.BigEndian.Uint16(b), b[2:], nil
}

func readU32(b []byte) (uint32, []byte, error) {
	if len(b) < 4 {
		return 0, nil, errShort
	}
	return binary.BigEndian.Uint32(b), b[4:], nil
}

func readU64(b []byte) (uint64, []byte, error) {
	if len(b) < 8 {
		return 0, nil, errShort
	}
	return binary.BigEndian.Uint64(b), b[8:], nil
}

func putString(b []byte, s string) []byte {
	var l [2]byte
	putU16(l[:], uint16(len(s)))
	b = append(b, l[:]...)
	b = append(b, s...)
	return b
}

func readString(b []byte) (string, []byte, error) {
	l, rest, err := readU16(b)
	if err != nil {
		return "", nil, err
	}
	if len(rest) < int(l) {
		return "", nil, errShort
	}
	return string(rest[:l]), rest[l:], nil
}

// encodeRoute serializes a route. Layout:
// family | bits | key(16) | expiresAt(8) | metric(4) | tag(8) | ttl(8) |
// u16 nexthopLen | nexthop.
func encodeRoute(r *Route) []byte {
	b := make([]byte, 0, 64+len(r.NextHop))
	b = append(b, byte(r.Prefix.family), byte(r.Prefix.bits))
	b = append(b, r.Prefix.addr[:]...)
	var tmp [8]byte
	putU64(tmp[:], uint64(r.ExpiresAt))
	b = append(b, tmp[:]...)
	putU32(tmp[:4], r.Metric)
	b = append(b, tmp[:4]...)
	putU64(tmp[:], r.Tag)
	b = append(b, tmp[:]...)
	putU64(tmp[:], uint64(r.TTL))
	b = append(b, tmp[:]...)
	b = putString(b, r.NextHop)
	return b
}

func decodeRoute(b []byte) (*Route, []byte, error) {
	if len(b) < 1+1+16+8+4+8+8+2 {
		return nil, nil, errShort
	}
	r := &Route{}
	r.Prefix.family = Family(b[0])
	if r.Prefix.family != V4 && r.Prefix.family != V6 {
		return nil, nil, errCorrupt
	}
	r.Prefix.bits = int(b[1])
	maxBits := r.Prefix.family.maxBits()
	if r.Prefix.bits < 0 || r.Prefix.bits > maxBits {
		return nil, nil, errCorrupt
	}
	b = b[2:]
	copy(r.Prefix.addr[:], b[:16])
	b = b[16:]
	r.ExpiresAt = int64(binary.BigEndian.Uint64(b))
	b = b[8:]
	r.Metric = binary.BigEndian.Uint32(b)
	b = b[4:]
	r.Tag = binary.BigEndian.Uint64(b)
	b = b[8:]
	r.TTL = time.Duration(binary.BigEndian.Uint64(b))
	b = b[8:]
	hop, rest, err := readString(b)
	if err != nil {
		return nil, nil, err
	}
	r.NextHop = hop
	return r, rest, nil
}

// writeRecord writes one CRC-protected record: type | u32 len | payload | u32 crc.
// The checksum makes a torn or partially flushed tail detectable on replay.
func writeRecord(w io.Writer, recType byte, payload []byte) error {
	hdr := make([]byte, 5)
	hdr[0] = recType
	putU32(hdr[1:], uint32(len(payload)))
	if _, err := w.Write(hdr); err != nil {
		return err
	}
	if _, err := w.Write(payload); err != nil {
		return err
	}
	h := crc32.New(crcTable)
	h.Write(hdr)
	h.Write(payload)
	var sum [4]byte
	putU32(sum[:], h.Sum32())
	_, err := w.Write(sum[:])
	return err
}

// readRecordBytes reads the raw on-disk bytes of one record (header + payload
// + checksum) without internal buffering, so the caller can hash exactly what
// was read. A torn tail is reported as io.EOF.
func readRecordBytes(r io.Reader) (byte, []byte, []byte, error) {
	hdr := make([]byte, 5)
	if _, err := io.ReadFull(r, hdr); err != nil {
		if err == io.ErrUnexpectedEOF {
			return 0, nil, nil, io.EOF
		}
		return 0, nil, nil, err
	}
	recType := hdr[0]
	length := binary.BigEndian.Uint32(hdr[1:])
	if int64(length) > maxRecordSize {
		return 0, nil, nil, errCorrupt
	}
	payload := make([]byte, length)
	if _, err := io.ReadFull(r, payload); err != nil {
		return 0, nil, nil, io.EOF
	}
	sum := make([]byte, 4)
	if _, err := io.ReadFull(r, sum); err != nil {
		return 0, nil, nil, io.EOF
	}
	h := crc32.New(crcTable)
	h.Write(hdr)
	h.Write(payload)
	if h.Sum32() != binary.BigEndian.Uint32(sum) {
		return 0, nil, nil, errCorrupt
	}
	return recType, payload, sum, nil
}

func encodeBatch(ops []Op) ([]byte, error) {
	out := make([]byte, 4)
	putU32(out, uint32(len(ops)))
	for _, op := range ops {
		out = append(out, byte(op.Kind))
		switch op.Kind {
		case OpUpsert:
			out = append(out, encodeRoute(&op.Route)...)
		case OpDelete:
			out = append(out, byte(op.Route.Prefix.family), byte(op.Route.Prefix.bits))
			out = append(out, op.Route.Prefix.addr[:]...)
		case OpSwitchHop:
			out = putString(out, op.OldHop)
			out = putString(out, op.NewHop)
		default:
			return nil, errCorrupt
		}
	}
	return out, nil
}

func decodeBatch(b []byte) ([]Op, error) {
	count, rest, err := readU32(b)
	if err != nil {
		return nil, err
	}
	if int64(count) > maxOpsPerBatch {
		return nil, errCorrupt
	}
	ops := make([]Op, 0, count)
	for i := uint32(0); i < count; i++ {
		if len(rest) < 1 {
			return nil, errShort
		}
		kind := OpKind(rest[0])
		rest = rest[1:]
		switch kind {
		case OpUpsert:
			r, tail, err := decodeRoute(rest)
			if err != nil {
				return nil, err
			}
			ops = append(ops, Op{Kind: OpUpsert, Route: *r})
			rest = tail
		case OpDelete:
			if len(rest) < 18 {
				return nil, errShort
			}
			p := Prefix{family: Family(rest[0]), bits: int(rest[1])}
			copy(p.addr[:], rest[2:18])
			rest = rest[18:]
			ops = append(ops, Op{Kind: OpDelete, Route: Route{Prefix: p}})
		case OpSwitchHop:
			oldHop, tail, err := readString(rest)
			if err != nil {
				return nil, err
			}
			newHop, tail2, err := readString(tail)
			if err != nil {
				return nil, err
			}
			ops = append(ops, Op{Kind: OpSwitchHop, OldHop: oldHop, NewHop: newHop})
			rest = tail2
		default:
			return nil, errCorrupt
		}
	}
	return ops, nil
}
