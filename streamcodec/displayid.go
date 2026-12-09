package streamcodec

import "fmt"

const (
	// DisplayIDVersion20 is the version tag of a DisplayID 2.0 base section.
	DisplayIDVersion20 = 0x20
	// ExtensionTag20 is the tag of a DisplayID 2.0 extension section.
	ExtensionTag20 = 0xE1

	// MaxSectionPayload is the largest encodable section payload in bytes.
	MaxSectionPayload = 251
	// MaxBlockPayload is the largest encodable data block payload in bytes.
	MaxBlockPayload = 248

	sectionHeaderSize = 3                     // tag, length, product-type/index
	sectionMinSize    = sectionHeaderSize + 1 // header + checksum
	blockHeaderSize   = 3                     // tag, revision/flags, payload length
)

// Block is a single DisplayID 2.0 variable-length data block.
type Block struct {
	Tag      byte
	Revision byte // 0..7; upper five bits of the on-wire byte are reserved
	Payload  []byte
}

// Section is one DisplayID 2.0 section (base or extension).
type Section struct {
	Extension   bool
	Index       byte // extension ordinal; 0 for the base section
	ProductType byte // product type identifier (base section only)
	Blocks      []Block

	// Raw holds the exact on-wire bytes of the section as parsed, including
	// padding and checksum. It is nil for programmatically built sections.
	Raw []byte
}

// DisplayID is a parsed DisplayID 2.0 structure: one base section followed
// by zero or more extension sections.
type DisplayID struct {
	Sections []Section
}

// ParseDisplayID decodes and fully validates a DisplayID 2.0 binary
// structure. Every section is bounds-checked, checksum-verified, and every
// data block is checked for payload overruns and reserved-bit violations.
// The input is never retained; all returned slices are copies, so the
// function is safe for concurrent use on shared input.
func ParseDisplayID(b []byte) (*DisplayID, error) {
	if len(b) == 0 {
		return nil, fmt.Errorf("displayid: %w: empty input", ErrTruncated)
	}
	d := &DisplayID{}
	off := 0
	for off < len(b) {
		sec, n, err := parseSection(b[off:], len(d.Sections) > 0, byte(len(d.Sections)))
		if err != nil {
			return nil, fmt.Errorf("displayid: section %d at offset %d: %w", len(d.Sections), off, err)
		}
		d.Sections = append(d.Sections, *sec)
		off += n
	}
	return d, nil
}

// parseSection parses one section from the front of b and returns the
// section and the number of bytes consumed.
func parseSection(b []byte, extension bool, index byte) (*Section, int, error) {
	if len(b) < sectionMinSize {
		return nil, 0, fmt.Errorf("%w: need at least %d bytes, have %d", ErrTruncated, sectionMinSize, len(b))
	}
	tag := b[0]
	if !extension {
		if tag != DisplayIDVersion20 {
			return nil, 0, fmt.Errorf("%w: 0x%02x", ErrBadVersion, tag)
		}
	} else if tag != ExtensionTag20 {
		return nil, 0, fmt.Errorf("%w: 0x%02x", ErrBadExtension, tag)
	}
	length := int(b[1])
	total := sectionHeaderSize + length + 1
	if len(b) < total {
		return nil, 0, fmt.Errorf("%w: section declares %d payload bytes, only %d remain",
			ErrTruncated, length, len(b)-sectionHeaderSize-1)
	}
	raw := b[:total]
	var sum byte
	for _, v := range raw {
		sum += v
	}
	if sum != 0 {
		return nil, 0, fmt.Errorf("%w: sum 0x%02x", ErrChecksum, sum)
	}
	sec := &Section{Extension: extension}
	if extension {
		sec.Index = b[2]
	} else {
		sec.ProductType = b[2]
	}
	if err := parseBlocks(raw[sectionHeaderSize:sectionHeaderSize+length], sec); err != nil {
		return nil, 0, err
	}
	sec.Raw = append([]byte(nil), raw...)
	return sec, total, nil
}

func parseBlocks(payload []byte, sec *Section) error {
	i := 0
	for i < len(payload) {
		if payload[i] == 0 {
			// Tag 0 is not a valid data block; the rest must be zero padding.
			for _, v := range payload[i:] {
				if v != 0 {
					return fmt.Errorf("%w at payload offset %d", ErrBadPadding, i)
				}
			}
			return nil
		}
		if i+blockHeaderSize > len(payload) {
			return fmt.Errorf("%w: block header at payload offset %d", ErrTruncated, i)
		}
		rev := payload[i+1]
		if rev&0xF8 != 0 {
			return fmt.Errorf("%w: 0x%02x at payload offset %d", ErrReservedBits, rev, i+1)
		}
		n := int(payload[i+2])
		if i+blockHeaderSize+n > len(payload) {
			return fmt.Errorf("%w: block at payload offset %d declares %d bytes, %d remain",
				ErrPayloadOverrun, i, n, len(payload)-i-blockHeaderSize)
		}
		sec.Blocks = append(sec.Blocks, Block{
			Tag:      payload[i],
			Revision: rev & 0x07,
			Payload:  append([]byte(nil), payload[i+blockHeaderSize:i+blockHeaderSize+n]...),
		})
		i += blockHeaderSize + n
	}
	return nil
}

// Marshal serializes the DisplayID structure. Sections carrying Raw bytes
// (i.e. produced by ParseDisplayID) are reproduced byte-for-byte; other
// sections are built canonically with no padding.
func (d *DisplayID) Marshal() ([]byte, error) {
	return d.AppendTo(nil)
}

// AppendTo appends the serialized structure to dst and returns the extended
// slice.
func (d *DisplayID) AppendTo(dst []byte) ([]byte, error) {
	if len(d.Sections) == 0 {
		return nil, fmt.Errorf("displayid: no sections to marshal")
	}
	for i := range d.Sections {
		sec := &d.Sections[i]
		if sec.Raw != nil {
			dst = append(dst, sec.Raw...)
			continue
		}
		var err error
		dst, err = appendSection(dst, sec, i > 0)
		if err != nil {
			return nil, fmt.Errorf("displayid: marshal section %d: %w", i, err)
		}
	}
	return dst, nil
}

func appendSection(dst []byte, sec *Section, extension bool) ([]byte, error) {
	size := 0
	for _, blk := range sec.Blocks {
		if blk.Revision > 7 {
			return nil, fmt.Errorf("%w: revision %d", ErrReservedBits, blk.Revision)
		}
		if len(blk.Payload) > MaxBlockPayload {
			return nil, fmt.Errorf("%w: block payload %d bytes", ErrPayloadOverrun, len(blk.Payload))
		}
		size += blockHeaderSize + len(blk.Payload)
	}
	if size > MaxSectionPayload {
		return nil, fmt.Errorf("%w: section payload %d bytes exceeds %d", ErrPayloadOverrun, size, MaxSectionPayload)
	}
	tag := byte(DisplayIDVersion20)
	third := sec.ProductType
	if extension {
		tag = ExtensionTag20
		third = sec.Index
	}
	start := len(dst)
	dst = append(dst, tag, byte(size), third)
	for _, blk := range sec.Blocks {
		dst = append(dst, blk.Tag, blk.Revision, byte(len(blk.Payload)))
		dst = append(dst, blk.Payload...)
	}
	var sum byte
	for _, v := range dst[start:] {
		sum += v
	}
	return append(dst, -sum), nil
}
