package tplcodec

import "fmt"

// FieldType enumerates the fixed-width scalar types supported inside a
// template block. TypeRaw exposes an unescaped byte slice and is the only
// type whose width is taken from FieldSpec.Size.
type FieldType uint8

const (
	TypeU8 FieldType = iota + 1
	TypeU16
	TypeU32
	TypeU64
	TypeI8
	TypeI16
	TypeI32
	TypeI64
	TypeRaw
)

// MaxGroupDepth bounds nested repeating groups. Both schema registration and
// runtime decoding enforce the limit, so adversarial frames cannot grow the
// parser stack without bound.
const MaxGroupDepth = 8

// FieldSpec describes one fixed-width field inside a block.
type FieldSpec struct {
	ID     int
	Name   string
	Offset int
	Type   FieldType
	Size   int // used only for TypeRaw; must be > 0
}

// VarFieldSpec describes one length-prefixed variable field.
type VarFieldSpec struct {
	ID   int
	Name string
}

// GroupSpec describes a repeating group. Groups may nest recursively up to
// MaxGroupDepth.
type GroupSpec struct {
	ID          int
	Name        string
	BlockLength int // minimum fixed-field width of every entry
	Fields      []FieldSpec
	Groups      []GroupSpec
	VarFields   []VarFieldSpec
}

// Template describes one root message layout.
type Template struct {
	ID          int
	Name        string
	BlockLength int
	Fields      []FieldSpec
	Groups      []GroupSpec
	VarFields   []VarFieldSpec
}

// Schema is an immutable, lookup-optimized collection of templates. A Schema
// is safe for concurrent use by any number of decoders.
type Schema struct {
	id        uint16
	templates map[uint16]Template
}

// NewSchema creates an empty schema carrying the given wire schema id.
func NewSchema(id uint16) *Schema {
	return &Schema{id: id, templates: make(map[uint16]Template)}
}

// ID returns the wire schema id.
func (s *Schema) ID() uint16 { return s.id }

// Register validates and stores a template. The template is copied by value;
// slices are referenced as supplied and must not be mutated afterwards.
func (s *Schema) Register(t Template) error {
	if t.ID <= 0 || t.ID > 65535 {
		return fmt.Errorf("%w: template id %d out of uint16", ErrInvalidSchema, t.ID)
	}
	if t.BlockLength < 0 {
		return fmt.Errorf("%w: template %d negative block length", ErrInvalidSchema, t.ID)
	}
	if err := validateFields(t.ID, "template", t.BlockLength, t.Fields); err != nil {
		return err
	}
	for i := range t.Groups {
		if err := validateGroup(t.ID, &t.Groups[i], 1); err != nil {
			return err
		}
	}
	if err := validateVarFields(t.ID, "template", t.VarFields); err != nil {
		return err
	}
	s.templates[uint16(t.ID)] = t
	return nil
}

func validateGroup(templateID int, g *GroupSpec, depth int) error {
	if depth > MaxGroupDepth {
		return fmt.Errorf("%w: template %d group %d exceeds depth %d",
			ErrInvalidSchema, templateID, g.ID, MaxGroupDepth)
	}
	if g.ID <= 0 {
		return fmt.Errorf("%w: template %d group id %d invalid", ErrInvalidSchema, templateID, g.ID)
	}
	if g.BlockLength < 0 {
		return fmt.Errorf("%w: template %d group %d negative block length",
			ErrInvalidSchema, templateID, g.ID)
	}
	if err := validateFields(templateID, "group", g.BlockLength, g.Fields); err != nil {
		return err
	}
	for i := range g.Groups {
		if err := validateGroup(templateID, &g.Groups[i], depth+1); err != nil {
			return err
		}
	}
	return validateVarFields(templateID, "group", g.VarFields)
}

func validateFields(templateID int, owner string, blockLength int, fields []FieldSpec) error {
	seen := make(map[int]struct{}, len(fields))
	for _, f := range fields {
		if f.ID <= 0 {
			return fmt.Errorf("%w: template %d %s field id %d invalid",
				ErrInvalidSchema, templateID, owner, f.ID)
		}
		if _, dup := seen[f.ID]; dup {
			return fmt.Errorf("%w: template %d %s field id %d duplicated",
				ErrInvalidSchema, templateID, owner, f.ID)
		}
		seen[f.ID] = struct{}{}
		size, err := fieldWidth(f)
		if err != nil {
			return fmt.Errorf("%w: template %d field %d: %v", ErrInvalidSchema, templateID, f.ID, err)
		}
		if f.Offset < 0 || f.Offset+size > blockLength {
			return fmt.Errorf("%w: template %d field %d offset %d size %d exceeds block %d",
				ErrInvalidSchema, templateID, f.ID, f.Offset, size, blockLength)
		}
	}
	return nil
}

func validateVarFields(templateID int, owner string, fields []VarFieldSpec) error {
	seen := make(map[int]struct{}, len(fields))
	for _, f := range fields {
		if f.ID <= 0 {
			return fmt.Errorf("%w: template %d %s var field id %d invalid",
				ErrInvalidSchema, templateID, owner, f.ID)
		}
		if _, dup := seen[f.ID]; dup {
			return fmt.Errorf("%w: template %d %s var field id %d duplicated",
				ErrInvalidSchema, templateID, owner, f.ID)
		}
		seen[f.ID] = struct{}{}
	}
	return nil
}

func fieldWidth(f FieldSpec) (int, error) {
	switch f.Type {
	case TypeU8, TypeI8:
		return 1, nil
	case TypeU16, TypeI16:
		return 2, nil
	case TypeU32, TypeI32:
		return 4, nil
	case TypeU64, TypeI64:
		return 8, nil
	case TypeRaw:
		if f.Size <= 0 {
			return 0, fmt.Errorf("raw field requires positive size")
		}
		return f.Size, nil
	default:
		return 0, fmt.Errorf("unknown field type %d", f.Type)
	}
}

// lookup returns the template registered under id.
func (s *Schema) lookup(id uint16) (Template, bool) {
	t, ok := s.templates[id]
	return t, ok
}
