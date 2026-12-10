package sbe

import (
	"math"
)

// NodeValue is one generic fixed-field value.
type NodeValueKind uint8

const (
	NodeUint NodeValueKind = iota + 1
	NodeInt
	NodeFloat
	NodeBytes
)

// NodeValue carries a scalar or fixed-byte-array value.
type NodeValue struct {
	Kind NodeValueKind
	U    uint64
	I    int64
	F    float64
	B    []byte
}

// NodeU creates an unsigned scalar value.
func NodeU(value uint64) NodeValue { return NodeValue{Kind: NodeUint, U: value} }

// NodeI creates a signed scalar value.
func NodeI(value int64) NodeValue { return NodeValue{Kind: NodeInt, I: value} }

// NodeF creates a floating-point scalar value.
func NodeF(value float64) NodeValue { return NodeValue{Kind: NodeFloat, F: value} }

// NodeB creates a fixed byte-array value.
func NodeB(value []byte) NodeValue { return NodeValue{Kind: NodeBytes, B: value} }

// Node is a schema-shaped generic message or repeating-group entry.
type Node struct {
	Values map[string]NodeValue
	Groups map[string][]*Node
	Data   map[string][]byte
}

// NewNode allocates the maps needed by a Node.
func NewNode() *Node {
	return &Node{
		Values: make(map[string]NodeValue),
		Groups: make(map[string][]*Node),
		Data:   make(map[string][]byte),
	}
}

// AppendNode encodes node for templateID and appends the exact frame to dst.
func AppendNode(dst []byte, schema *Schema, templateID uint16, node *Node) ([]byte, error) {
	if schema == nil {
		return dst, violation(ErrInvalidArgument, CodeSchema, 0, "nil schema")
	}
	if err := schema.Compile(); err != nil {
		return dst, err
	}
	template := schema.Templates[templateID]
	if template == nil {
		return dst, violation(ErrSchema, CodeTemplate, 2, "unknown templateId=%d", templateID)
	}
	size, err := nodeMessageSize(template, node)
	if err != nil {
		return dst, err
	}
	if cap(dst) < size {
		dst = make([]byte, 0, size)
	}
	dst = dst[:size]
	if err := EncodeNode(dst, schema, template, node); err != nil {
		return dst, err
	}
	return dst, nil
}

// EncodeNode writes node into dst, which must have length at least the encoded
// size returned by NodeEncodedSize.
func EncodeNode(dst []byte, schema *Schema, template *Template, node *Node) error {
	if schema == nil || template == nil {
		return violation(ErrInvalidArgument, CodeSchema, 0, "nil schema or template")
	}
	size, err := nodeMessageSize(template, node)
	if err != nil {
		return err
	}
	if len(dst) < size {
		return violation(ErrInvalidArgument, CodeInvalidArgument, len(dst), "destination has %d bytes, need %d", len(dst), size)
	}

	writeHeader(dst, Header{
		BlockLength: uint16(template.RootBlockLength),
		TemplateID:  template.ID,
		SchemaID:    schema.SchemaID,
		Version:     schema.Version,
	})

	rootBlock := dst[HeaderSize : HeaderSize+template.RootBlockLength]
	clear(rootBlock)
	if err := encodeFields(template.Fields, node.Values, rootBlock); err != nil {
		return err
	}
	for _, group := range template.Groups {
		entries := node.Groups[group.Name]
		dimension := rootBlock[group.HeaderOffset : group.HeaderOffset+group.DimensionSize]
		if err := writeDimension(dimension, group, len(entries)); err != nil {
			return err
		}
	}

	pos := HeaderSize + template.RootBlockLength
	pos, err = encodeGroupSections(dst, pos, template.Groups, node.Groups)
	if err != nil {
		return err
	}
	pos, err = encodeDataList(dst, pos, template.Data, node.Data)
	if err != nil {
		return err
	}
	if pos != len(dst) {
		return violation(ErrOverflow, CodeOverflow, pos, "encoded position %d != frame size %d", pos, len(dst))
	}
	return nil
}

// NodeEncodedSize calculates the exact wire size of a generic node.
func NodeEncodedSize(template *Template, node *Node) (int, error) {
	return nodeMessageSize(template, node)
}

func nodeMessageSize(template *Template, node *Node) (int, error) {
	if template == nil {
		return 0, violation(ErrInvalidArgument, CodeSchema, 0, "nil template")
	}
	if node == nil {
		return 0, violation(ErrInvalidArgument, CodeInvalidArgument, 0, "nil node")
	}
	size := HeaderSize + template.RootBlockLength
	for _, group := range template.Groups {
		entries := node.Groups[group.Name]
		if err := checkCountWidth(group.CountWidth, len(entries), group.Name); err != nil {
			return 0, err
		}
		sectionSize, err := groupSectionSize(group, entries)
		if err != nil {
			return 0, err
		}
		newSize, ok := addInt(size, sectionSize)
		if !ok || newSize < 0 {
			return 0, violation(ErrOverflow, CodeOverflow, 0, "message size overflow")
		}
		size = newSize
	}
	for _, item := range template.Data {
		value := node.Data[item.Name]
		if err := checkLengthWidth(item.LengthWidth, len(value), item.Name); err != nil {
			return 0, err
		}
		newSize, ok := addInt(size, int(item.LengthWidth)+len(value))
		if !ok || newSize < 0 {
			return 0, violation(ErrOverflow, CodeOverflow, 0, "message size overflow")
		}
		size = newSize
	}
	return size, nil
}

func groupSectionSize(group *Group, entries []*Node) (int, error) {
	total := 0
	for index, entry := range entries {
		if entry == nil {
			return 0, violation(ErrInvalidArgument, CodeDimension, 0, "group %s entry %d is nil", group.Name, index)
		}
		newTotal, ok := addInt(total, group.BlockLength)
		if !ok {
			return 0, violation(ErrOverflow, CodeOverflow, 0, "group block size overflow")
		}
		total = newTotal
		for _, child := range group.Groups {
			childEntries := entry.Groups[child.Name]
			if err := checkCountWidth(child.CountWidth, len(childEntries), child.Name); err != nil {
				return 0, err
			}
			childSize, err := groupSectionSize(child, childEntries)
			if err != nil {
				return 0, err
			}
			total, ok = addInt(total, childSize)
			if !ok {
				return 0, violation(ErrOverflow, CodeOverflow, 0, "nested group size overflow")
			}
		}
		for _, item := range group.Data {
			value := entry.Data[item.Name]
			if err := checkLengthWidth(item.LengthWidth, len(value), item.Name); err != nil {
				return 0, err
			}
			total, ok = addInt(total, int(item.LengthWidth)+len(value))
			if !ok {
				return 0, violation(ErrOverflow, CodeOverflow, 0, "group variable data size overflow")
			}
		}
	}
	return total, nil
}

func checkCountWidth(width CountWidth, count int, name string) error {
	if count < 0 || uint64(count) > width.max() {
		return violation(ErrDimension, CodeDimension, 0, "group %s count %d does not fit width %d (max %d)", name, count, width, width.max())
	}
	return nil
}

func checkLengthWidth(width CountWidth, length int, name string) error {
	if length < 0 || uint64(length) > width.max() {
		return violation(ErrVarData, CodeVarData, 0, "variable %s length %d does not fit width %d (max %d)", name, length, width, width.max())
	}
	return nil
}

func writeDimension(dst []byte, group *Group, count int) error {
	if len(dst) < group.DimensionSize {
		return violation(ErrOverflow, CodeDimension, 0, "dimension destination too small for %s", group.Name)
	}
	putUint16(dst[0:2], uint16(group.BlockLength))
	return putWidth(group.CountWidth, dst[2:], uint64(count))
}

func encodeGroupSections(dst []byte, pos int, groups []*Group, nodeGroups map[string][]*Node) (int, error) {
	for _, group := range groups {
		entries := nodeGroups[group.Name]
		for _, entry := range entries {
			if entry == nil {
				return pos, violation(ErrInvalidArgument, CodeDimension, pos, "nil entry in group %s", group.Name)
			}
			blockEnd, ok := addInt(pos, group.BlockLength)
			if !ok || blockEnd > len(dst) {
				return pos, violation(ErrOverflow, CodeOverflow, pos, "group %s block exceeds destination", group.Name)
			}
			block := dst[pos:blockEnd]
			clear(block)
			if err := encodeFields(group.Fields, entry.Values, block); err != nil {
				return pos, err
			}
			for _, child := range group.Groups {
				childEntries := entry.Groups[child.Name]
				dimension := block[child.HeaderOffset : child.HeaderOffset+child.DimensionSize]
				if err := writeDimension(dimension, child, len(childEntries)); err != nil {
					return pos, err
				}
			}
			pos = blockEnd
			var err error
			pos, err = encodeGroupSections(dst, pos, group.Groups, entry.Groups)
			if err != nil {
				return pos, err
			}
			pos, err = encodeDataList(dst, pos, group.Data, entry.Data)
			if err != nil {
				return pos, err
			}
		}
	}
	return pos, nil
}

func encodeDataList(dst []byte, pos int, items []VarData, values map[string][]byte) (int, error) {
	for _, item := range items {
		value := values[item.Name]
		width := int(item.LengthWidth)
		end, ok := addInt(pos, width+len(value))
		if !ok || end > len(dst) {
			return pos, violation(ErrVarData, CodeVarData, pos, "variable %s exceeds destination", item.Name)
		}
		if err := putWidth(item.LengthWidth, dst[pos:pos+width], uint64(len(value))); err != nil {
			return pos, err
		}
		copy(dst[pos+width:end], value)
		pos = end
	}
	return pos, nil
}

func encodeFields(fields []Field, values map[string]NodeValue, block []byte) error {
	for _, field := range fields {
		size := field.Type.EncodedSize()
		if field.Offset < 0 || field.Offset+size > len(block) {
			return violation(ErrBlockLength, CodeBlockLength, field.Offset, "field %s outside block", field.Name)
		}
		value, ok := values[field.Name]
		if !ok {
			continue
		}
		raw := block[field.Offset : field.Offset+size]
		if err := encodeFieldValue(field.Type, value, raw); err != nil {
			return violation(ErrInvalidArgument, CodeInvalidArgument, field.Offset, "field %s: %v", field.Name, err)
		}
	}
	for name := range values {
		if findField(fields, name) == nil {
			return violation(ErrInvalidArgument, CodeSchema, 0, "unknown field %q", name)
		}
	}
	return nil
}

func findField(fields []Field, name string) *Field {
	for i := range fields {
		if fields[i].Name == name {
			return &fields[i]
		}
	}
	return nil
}

func encodeFieldValue(typ Type, value NodeValue, raw []byte) error {
	if value.Kind == NodeBytes {
		if len(value.B) != len(raw) {
			return violation(ErrInvalidArgument, CodeInvalidArgument, 0, "bytes length %d != field size %d", len(value.B), len(raw))
		}
		copy(raw, value.B)
		return nil
	}
	if typ.Array > 1 {
		return violation(ErrInvalidArgument, CodeInvalidArgument, 0, "packed array field requires NodeBytes")
	}
	if typ.Float {
		if value.Kind != NodeFloat {
			return violation(ErrInvalidArgument, CodeInvalidArgument, 0, "float field requires NodeFloat")
		}
		switch typ.Width {
		case 4:
			putUint32(raw, math.Float32bits(float32(value.F)))
		case 8:
			putUint64(raw, math.Float64bits(value.F))
		default:
			return violation(ErrInvalidArgument, CodeInvalidArgument, 0, "unsupported float width %d", typ.Width)
		}
		return nil
	}

	var unsigned uint64
	switch value.Kind {
	case NodeUint:
		unsigned = value.U
	case NodeInt:
		if value.I < 0 {
			if !typ.Signed {
				return violation(ErrInvalidArgument, CodeInvalidArgument, 0, "negative value for unsigned field")
			}
			unsigned = uint64(value.I)
		} else {
			unsigned = uint64(value.I)
		}
	case NodeFloat:
		return violation(ErrInvalidArgument, CodeInvalidArgument, 0, "integer field requires NodeUint or NodeInt")
	default:
		return violation(ErrInvalidArgument, CodeInvalidArgument, 0, "unsupported value kind")
	}

	if typ.Signed {
		switch typ.Width {
		case 1:
			if value.Kind == NodeInt && (value.I < math.MinInt8 || value.I > math.MaxInt8) {
				return outOfRange()
			}
			raw[0] = byte(int8(unsigned))
		case 2:
			if value.Kind == NodeInt && (value.I < math.MinInt16 || value.I > math.MaxInt16) {
				return outOfRange()
			}
			putUint16(raw, uint16(int16(unsigned)))
		case 4:
			if value.Kind == NodeInt && (value.I < math.MinInt32 || value.I > math.MaxInt32) {
				return outOfRange()
			}
			putUint32(raw, uint32(int32(unsigned)))
		case 8:
			if value.Kind == NodeInt && (value.I < math.MinInt64 || value.I > math.MaxInt64) {
				return outOfRange()
			}
			putUint64(raw, uint64(int64(unsigned)))
		default:
			return violation(ErrInvalidArgument, CodeInvalidArgument, 0, "unsupported signed width %d", typ.Width)
		}
		return nil
	}

	max := uint64(0)
	switch typ.Width {
	case 1:
		max = math.MaxUint8
	case 2:
		max = math.MaxUint16
	case 4:
		max = math.MaxUint32
	case 8:
		max = math.MaxUint64
	default:
		return violation(ErrInvalidArgument, CodeInvalidArgument, 0, "unsupported unsigned width %d", typ.Width)
	}
	if unsigned > max {
		return outOfRange()
	}
	switch typ.Width {
	case 1:
		raw[0] = byte(unsigned)
	case 2:
		putUint16(raw, uint16(unsigned))
	case 4:
		putUint32(raw, uint32(unsigned))
	case 8:
		putUint64(raw, unsigned)
	}
	return nil
}

func outOfRange() error {
	return violation(ErrOverflow, CodeOverflow, 0, "value does not fit field type")
}

// DecodeNode walks a frame and returns a generic schema-shaped Node. Byte
// slices in the returned Node alias buf.
func DecodeNode(buf []byte, schema *Schema) (*Node, error) {
	visitor := &nodeVisitor{root: NewNode()}
	visitor.stack = []*Node{visitor.root}
	if _, err := Walk(buf, schema, visitor); err != nil {
		return nil, err
	}
	return visitor.root, nil
}

type nodeVisitor struct {
	root  *Node
	stack []*Node
}

func (v *nodeVisitor) Header(Header) error             { return nil }
func (v *nodeVisitor) Group(int, *Group, uint64) error { return nil }

func (v *nodeVisitor) Entry(_ int, group *Group, _ uint64) error {
	parent := v.stack[len(v.stack)-1]
	entry := NewNode()
	parent.Groups[group.Name] = append(parent.Groups[group.Name], entry)
	v.stack = append(v.stack, entry)
	return nil
}

func (v *nodeVisitor) EntryEnd(_ int, _ *Group, _ uint64) error {
	if len(v.stack) <= 1 {
		return violation(ErrInvalidArgument, CodeDimension, 0, "node visitor stack underflow")
	}
	v.stack = v.stack[:len(v.stack)-1]
	return nil
}

func (v *nodeVisitor) Field(_ int, field Field, raw []byte) error {
	current := v.stack[len(v.stack)-1]
	current.Values[field.Name] = decodeNodeField(field.Type, raw)
	return nil
}

func (v *nodeVisitor) VarData(_ int, data VarData, raw []byte) error {
	current := v.stack[len(v.stack)-1]
	current.Data[data.Name] = raw
	return nil
}

func decodeNodeField(typ Type, raw []byte) NodeValue {
	if typ.Float {
		switch typ.Width {
		case 4:
			return NodeF(float64(math.Float32frombits(readUint32(raw))))
		case 8:
			return NodeF(math.Float64frombits(readUint64(raw)))
		}
	}
	if typ.Signed {
		switch typ.Width {
		case 1:
			return NodeI(int64(int8(raw[0])))
		case 2:
			return NodeI(int64(int16(readUint16(raw))))
		case 4:
			return NodeI(int64(int32(readUint32(raw))))
		case 8:
			return NodeI(int64(int64(readUint64(raw))))
		}
	}
	switch typ.Width {
	case 1:
		if typ.Array > 1 {
			return NodeB(raw)
		}
		return NodeU(uint64(raw[0]))
	case 2:
		return NodeU(uint64(readUint16(raw)))
	case 4:
		return NodeU(uint64(readUint32(raw)))
	case 8:
		return NodeU(readUint64(raw))
	default:
		return NodeB(raw)
	}
}
