package llmnr

// Flags is the two-octet LLMNR header flags field.
type Flags uint16

// IsResponse reports whether the QR bit is set.
func (f Flags) IsResponse() bool { return uint16(f)&FlagQR != 0 }

// Opcode returns the 4-bit opcode. LLMNR permits only zero.
func (f Flags) Opcode() uint16 { return (uint16(f) & opcodeMask) >> 11 }

// Conflict returns the C bit.
func (f Flags) Conflict() bool { return uint16(f)&FlagC != 0 }

// Truncated returns the TC bit.
func (f Flags) Truncated() bool { return uint16(f)&FlagTC != 0 }

// Tentative returns the T bit.
func (f Flags) Tentative() bool { return uint16(f)&FlagT != 0 }

// RCode returns the 4-bit response code.
func (f Flags) RCode() uint16 { return uint16(f) & rcodeMask }

// Header mirrors the fixed 12-octet LLMNR header.
type Header struct {
	ID      uint16
	Flags   Flags
	QDCount uint16
	ANCount uint16
	NSCount uint16
	ARCount uint16
}

// Name is a validated LLMNR name stored without its wire length octets.
// Labels holds the concatenated label octets and Lens holds their lengths;
// the root name has zero labels. Backing storage is owned by the Message
// that decoded it.
type Name struct {
	Labels []byte
	Lens   []uint8
}

// IsRoot reports whether the name is the root name (zero labels).
func (n Name) IsRoot() bool { return len(n.Lens) == 0 }

// Len returns the number of labels.
func (n Name) Len() int { return len(n.Lens) }

// Label returns label i; the returned slice aliases the message storage.
func (n Name) Label(i int) []byte {
	if i < 0 || i >= len(n.Lens) {
		return nil
	}
	start := 0
	for j := 0; j < i; j++ {
		start += int(n.Lens[j])
	}
	return n.Labels[start : start+int(n.Lens[i])]
}

// WireLen returns the number of octets the name occupies without
// compression, including the terminating zero-length octet.
func (n Name) WireLen() int {
	total := 1
	for _, labelLen := range n.Lens {
		total += int(labelLen) + 1
	}
	return total
}

// String renders the conventional dotted presentation form.
func (n Name) String() string {
	if n.IsRoot() {
		return "."
	}
	buf := make([]byte, 0, n.WireLen())
	offset := 0
	for i, labelLen := range n.Lens {
		if i > 0 {
			buf = append(buf, '.')
		}
		buf = append(buf, n.Labels[offset:offset+int(labelLen)]...)
		offset += int(labelLen)
	}
	return string(buf)
}

// Equal reports whether two names match, comparing labels case-insensitively
// as required for LLMNR names.
func (n Name) Equal(other Name) bool {
	if len(n.Lens) != len(other.Lens) {
		return false
	}
	offsetA, offsetB := 0, 0
	for i, labelLen := range n.Lens {
		if other.Lens[i] != labelLen {
			return false
		}
		length := int(labelLen)
		if !equalFold(n.Labels[offsetA:offsetA+length],
			other.Labels[offsetB:offsetB+length]) {
			return false
		}
		offsetA += length
		offsetB += length
	}
	return true
}

// Question is one entry of the question section.
type Question struct {
	Name  Name
	Type  uint16
	Class uint16
}

// ResourceRecord is one entry of an answer, authority or additional section.
// RData aliases the original packet bytes and stays valid until the owning
// Message is reset or reused.
type ResourceRecord struct {
	Name  Name
	Type  uint16
	Class uint16
	TTL   uint32
	RData []byte
}

// Message is a decoded LLMNR packet. Reuse a single Message with DecodeInto
// across many frames to avoid allocations; Reset releases all references to
// previously decoded packets.
type Message struct {
	Header Header

	Questions  []Question
	Answers    []ResourceRecord
	Authority  []ResourceRecord
	Additional []ResourceRecord

	nameBuf []byte
	lensBuf []uint8

	questionBacking []Question
	recordBacking   []ResourceRecord
}

// Reset clears the message and drops every reference to decoded input.
func (m *Message) Reset() {
	m.Header = Header{}
	m.Questions = m.Questions[:0]
	m.Answers = m.Answers[:0]
	m.Authority = m.Authority[:0]
	m.Additional = m.Additional[:0]
	m.nameBuf = m.nameBuf[:0]
	m.lensBuf = m.lensBuf[:0]
}

func equalFold(a, b []byte) bool {
	if len(a) != len(b) {
		return false
	}
	for i := range a {
		if lowerASCII(a[i]) != lowerASCII(b[i]) {
			return false
		}
	}
	return true
}

func lowerASCII(c byte) byte {
	if c >= 'A' && c <= 'Z' {
		return c + ('a' - 'A')
	}
	return c
}
