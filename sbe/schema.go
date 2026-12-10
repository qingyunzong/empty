package sbe

import (
	"fmt"
	"math"
	"sync"
	"sync/atomic"
)

// CountWidth selects the unsigned integer width of a group count or variable
// data length prefix. The standard SBE group dimension uses a uint16 count;
// compact and 32-bit dimensions are also accepted.
type CountWidth uint8

const (
	Width8  CountWidth = 1
	Width16 CountWidth = 2
	Width32 CountWidth = 4
)

func (w CountWidth) valid() bool { return w == Width8 || w == Width16 || w == Width32 }

func (w CountWidth) max() uint64 {
	switch w {
	case Width8:
		return math.MaxUint8
	case Width16:
		return math.MaxUint16
	case Width32:
		return math.MaxUint32
	default:
		return 0
	}
}

// Type describes one fixed-width SBE field. Array is the number of packed
// primitive elements; Raw(n) and Char(n) create fixed byte arrays.
type Type struct {
	Name   string
	Width  int
	Array  int
	Signed bool
	Float  bool
}

func (t Type) EncodedSize() int {
	if t.Width <= 0 {
		return 0
	}
	if t.Array <= 0 {
		return t.Width
	}
	return t.Width * t.Array
}

// Scalar type constructors use SBE's little-endian wire representation.
func U8() Type  { return Type{Name: "uint8", Width: 1} }
func I8() Type  { return Type{Name: "int8", Width: 1, Signed: true} }
func U16() Type { return Type{Name: "uint16", Width: 2} }
func I16() Type { return Type{Name: "int16", Width: 2, Signed: true} }
func U32() Type { return Type{Name: "uint32", Width: 4} }
func I32() Type { return Type{Name: "int32", Width: 4, Signed: true} }
func U64() Type { return Type{Name: "uint64", Width: 8} }
func I64() Type { return Type{Name: "int64", Width: 8, Signed: true} }
func F32() Type { return Type{Name: "float32", Width: 4, Float: true} }
func F64() Type { return Type{Name: "float64", Width: 8, Float: true} }

// Raw creates a fixed-size opaque byte array or fixed character field.
func Raw(size int) Type { return Type{Name: "bytes", Width: 1, Array: size} }

// Field is a fixed-offset member of a root block or group entry block.
type Field struct {
	Name   string
	ID     uint16
	Offset int
	Type   Type
}

// FieldDef creates a field whose offset is assigned compactly by Compile.
func FieldDef(name string, id uint16, typ Type) Field {
	return Field{Name: name, ID: id, Offset: -1, Type: typ}
}

// FieldAt creates a field at an explicit offset. Explicit gaps are preserved.
func FieldAt(name string, id uint16, typ Type, offset int) Field {
	return Field{Name: name, ID: id, Offset: offset, Type: typ}
}

// VarData is a length-prefixed trailing variable-length member.
type VarData struct {
	Name        string
	ID          uint16
	LengthWidth CountWidth
}

func VarDataDef(name string, id uint16, width CountWidth) VarData {
	return VarData{Name: name, ID: id, LengthWidth: width}
}

// Group is a nested repeating group. HeaderOffset and BlockLength are filled
// by Schema.Compile and constitute the trusted template contract.
type Group struct {
	Name       string
	ID         uint16
	CountWidth CountWidth
	Fields     []Field
	Groups     []*Group
	Data       []VarData

	HeaderOffset  int
	BlockLength   int
	DimensionSize int
}

// NewGroup constructs a group with an unassigned dimension offset.
func NewGroup(name string, id uint16, countWidth CountWidth, fields []Field, groups []*Group, data []VarData) *Group {
	return &Group{
		Name:         name,
		ID:           id,
		CountWidth:   countWidth,
		Fields:       fields,
		Groups:       groups,
		Data:         data,
		HeaderOffset: -1,
	}
}

// Template is one registered SBE message template.
type Template struct {
	ID              uint16
	Name            string
	Fields          []Field
	Groups          []*Group
	Data            []VarData
	RootBlockLength int
}

// NewTemplate constructs a template.
func NewTemplate(id uint16, name string, fields []Field, groups []*Group, data []VarData) *Template {
	return &Template{ID: id, Name: name, Fields: fields, Groups: groups, Data: data}
}

// Schema is a zero-dependency SBE template registry for one schema ID/version.
type Schema struct {
	SchemaID  uint16
	Version   uint16
	Templates map[uint16]*Template
	MaxDepth  int
	compileMu sync.Mutex
	compiled  atomic.Bool
}

// NewSchema creates an empty schema registry.
func NewSchema(schemaID, version uint16) *Schema {
	return &Schema{
		SchemaID:  schemaID,
		Version:   version,
		Templates: make(map[uint16]*Template),
		MaxDepth:  DefaultMaxDepth,
	}
}

// Add registers a template and recompiles the schema layout.
func (s *Schema) Add(template *Template) error {
	if s == nil {
		return violation(ErrInvalidArgument, CodeSchema, 0, "nil schema")
	}
	if template == nil {
		return violation(ErrInvalidArgument, CodeSchema, 0, "nil template")
	}
	if _, exists := s.Templates[template.ID]; exists {
		return violation(ErrSchema, CodeSchema, 0, "duplicate template id %d", template.ID)
	}
	s.Templates[template.ID] = template
	return s.Compile()
}

// TemplateForHeader resolves and authenticates the template named by a header.
func (s *Schema) TemplateForHeader(h Header) (*Template, error) {
	if err := s.Compile(); err != nil {
		return nil, err
	}
	if h.SchemaID != s.SchemaID {
		return nil, violation(ErrSchema, CodeSchema, 4, "header schemaId=%d does not match schema %d", h.SchemaID, s.SchemaID)
	}
	if h.Version != s.Version {
		return nil, violation(ErrSchema, CodeSchema, 6, "header version=%d does not match schema version %d", h.Version, s.Version)
	}
	template := s.Templates[h.TemplateID]
	if template == nil {
		return nil, violation(ErrSchema, CodeTemplate, 2, "unknown templateId=%d", h.TemplateID)
	}
	return template, nil
}

type layoutInterval struct {
	start int
	end   int
	what  string
}

// Compile assigns compact offsets, checks overlap and overflow, and computes
// every root/group block length as a uint16 wire contract. It is safe for
// concurrent use after the first successful compilation.
func (s *Schema) Compile() error {
	if s == nil {
		return violation(ErrInvalidArgument, CodeSchema, 0, "nil schema")
	}
	if s.compiled.Load() {
		return nil
	}
	s.compileMu.Lock()
	defer s.compileMu.Unlock()
	if s.compiled.Load() {
		return nil
	}
	if s.MaxDepth <= 0 || s.MaxDepth > 128 {
		return violation(ErrInvalidArgument, CodeDepth, 0, "MaxDepth must be in [1,128], got %d", s.MaxDepth)
	}
	if len(s.Templates) == 0 {
		return violation(ErrInvalidArgument, CodeSchema, 0, "schema has no templates")
	}
	for id, template := range s.Templates {
		if template == nil {
			return violation(ErrSchema, CodeTemplate, 0, "template %d is nil", id)
		}
		if template.ID != id {
			return violation(ErrSchema, CodeTemplate, 0, "map key %d disagrees with template id %d", id, template.ID)
		}
		blockLength, err := compileBlock(0, template.Fields, template.Groups, s.MaxDepth)
		if err != nil {
			return fmt.Errorf("compile template %d (%s): %w", template.ID, template.Name, err)
		}
		template.RootBlockLength = blockLength
	}
	s.compiled.Store(true)
	return nil
}

func compileBlock(depth int, fields []Field, groups []*Group, maxDepth int) (int, error) {
	if depth > maxDepth {
		return 0, violation(ErrDepth, CodeDepth, 0, "nesting depth exceeds %d", maxDepth)
	}
	var intervals []layoutInterval
	cursor := 0

	for i := range fields {
		field := &fields[i]
		size := field.Type.EncodedSize()
		if size <= 0 {
			return 0, violation(ErrInvalidArgument, CodeSchema, 0, "field %s has invalid type size", field.Name)
		}
		if field.Offset < 0 {
			field.Offset = cursor
		}
		if field.Offset < 0 {
			return 0, violation(ErrInvalidArgument, CodeSchema, 0, "field %s has negative offset", field.Name)
		}
		end, ok := addInt(field.Offset, size)
		if !ok || end > math.MaxUint16 {
			return 0, violation(ErrOverflow, CodeOverflow, field.Offset, "field %s exceeds uint16 block", field.Name)
		}
		if err := reserveInterval(&intervals, field.Offset, end, "field "+field.Name); err != nil {
			return 0, err
		}
		if end > cursor {
			cursor = end
		}
	}

	for _, group := range groups {
		if group == nil {
			return 0, violation(ErrInvalidArgument, CodeSchema, 0, "nil group")
		}
		if !group.CountWidth.valid() {
			return 0, violation(ErrInvalidArgument, CodeDimension, 0, "group %s has invalid count width", group.Name)
		}
		dimensionSize := 2 + int(group.CountWidth)
		group.DimensionSize = dimensionSize
		if group.HeaderOffset < 0 {
			group.HeaderOffset = cursor
		}
		if group.HeaderOffset < 0 {
			return 0, violation(ErrInvalidArgument, CodeDimension, group.HeaderOffset, "group %s has negative header offset", group.Name)
		}
		headerEnd, ok := addInt(group.HeaderOffset, dimensionSize)
		if !ok || headerEnd > math.MaxUint16 {
			return 0, violation(ErrOverflow, CodeOverflow, group.HeaderOffset, "group %s dimension exceeds uint16 block", group.Name)
		}
		if err := reserveInterval(&intervals, group.HeaderOffset, headerEnd, "dimension "+group.Name); err != nil {
			return 0, err
		}
		childBlockLength, err := compileBlock(depth+1, group.Fields, group.Groups, maxDepth)
		if err != nil {
			return 0, fmt.Errorf("group %s: %w", group.Name, err)
		}
		if childBlockLength == 0 {
			return 0, violation(ErrInvalidArgument, CodeDimension, group.HeaderOffset, "group %s must have a non-empty entry block", group.Name)
		}
		group.BlockLength = childBlockLength
		if headerEnd > cursor {
			cursor = headerEnd
		}
	}

	if cursor > math.MaxUint16 {
		return 0, violation(ErrOverflow, CodeOverflow, cursor, "compiled block length %d exceeds uint16", cursor)
	}
	return cursor, nil
}

func reserveInterval(intervals *[]layoutInterval, start, end int, what string) error {
	for _, existing := range *intervals {
		if start < existing.end && existing.start < end {
			return violation(ErrSchema, CodeSchema, start, "%s overlaps %s at [%d,%d)", what, existing.what, existing.start, existing.end)
		}
	}
	*intervals = append(*intervals, layoutInterval{start: start, end: end, what: what})
	return nil
}
