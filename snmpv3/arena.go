package snmpv3

// oidArenaCapacity is the hot-path storage for OID arcs in one Message decode.
// Realistic SNMP Trap messages use well under this many arcs. Messages with
// larger OID sets automatically fall back to independently allocated OIDs.
const oidArenaCapacity = 64

type oidArena struct {
	arcs [oidArenaCapacity]uint64
	used int
}

// messageLayout keeps the returned Message, its optional ScopedPDU and the
// hot-path OID arena in one heap allocation. Interior pointers keep the whole
// layout alive while decoded OID slices reference the arena array.
type messageLayout struct {
	Message
	Scoped   ScopedPDU
	oidArena oidArena
}

type OIDDecoder func(content []byte) (OID, error)

// decodeOID parses one OID into the arena when enough contiguous space remains.
// Returned slices use exact capacity so callers cannot append into adjacent
// arena OIDs.
func (a *oidArena) decodeOID(content []byte) (OID, error) {
	if a.used+len(content)+1 > oidArenaCapacity {
		return decodeOID(content)
	}

	start := a.used
	pos := 0
	for pos < len(content) {
		groupStart := pos
		var arc uint64
		for {
			if pos >= len(content) {
				return nil, wrapParse("OID", ErrTruncated)
			}
			octet := content[pos]
			pos++
			payload := uint64(octet & 0x7F)
			if arc > (^uint64(0)-payload)/128 {
				return nil, wrapParse("OID", ErrIntegerOverflow)
			}
			arc = arc*128 + payload
			if octet&0x80 == 0 {
				break
			}
			if pos-groupStart > 10 {
				return nil, wrapParse("OID", ErrIntegerOverflow)
			}
		}
		if content[groupStart] == 0x80 {
			return nil, wrapParse("OID", ErrNonCanonicalInteger)
		}
		a.arcs[a.used] = arc
		a.used++
	}

	rawCount := a.used - start
	if rawCount < 2 {
		return nil, wrapParse("OID", ErrInvalidOID)
	}

	combined := a.arcs[start]
	var first, second uint64
	switch {
	case combined < 40:
		first = 0
		second = combined
	case combined < 80:
		first = 1
		second = combined - 40
	default:
		first = 2
		second = combined - 80
	}

	for index := a.used - 1; index >= start+1; index-- {
		a.arcs[index+1] = a.arcs[index]
	}
	a.arcs[start] = first
	a.arcs[start+1] = second
	a.used++

	if a.used-start > MaxOIDArcs {
		return nil, wrapParse("OID", ErrInvalidOID)
	}
	return OID(a.arcs[start:a.used:a.used]), nil
}
