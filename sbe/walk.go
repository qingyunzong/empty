package sbe

import (
	"fmt"
)

// Span describes the validated extent of one SBE frame inside a byte slice.
type Span struct {
	Header   Header
	Template *Template
	Start    int
	End      int
}

// Frame is one strict, non-aliasing? frame view. Bytes aliases the input stream.
type Frame struct {
	Header   Header
	Template *Template
	Bytes    []byte
	Start    int
	End      int
}

// Visitor receives deterministic decode events while Walk validates a frame.
// Every byte slice passed to a callback aliases the input buffer and is valid
// only for the duration of that callback.
type Visitor interface {
	Header(h Header) error
	Group(depth int, group *Group, count uint64) error
	Entry(depth int, group *Group, index uint64) error
	Field(depth int, field Field, raw []byte) error
	VarData(depth int, data VarData, raw []byte) error
	EntryEnd(depth int, group *Group, index uint64) error
}

// BaseVisitor provides no-op implementations for all Visitor methods.
type BaseVisitor struct{}

func (BaseVisitor) Header(Header) error                { return nil }
func (BaseVisitor) Group(int, *Group, uint64) error    { return nil }
func (BaseVisitor) Entry(int, *Group, uint64) error    { return nil }
func (BaseVisitor) Field(int, Field, []byte) error     { return nil }
func (BaseVisitor) VarData(int, VarData, []byte) error { return nil }
func (BaseVisitor) EntryEnd(int, *Group, uint64) error { return nil }

// VerifyFrame parses and proves the complete structural extent of one SBE
// message. It does not require bytes after the frame to be absent; use
// Schema.Split for a concatenated stream or VerifyExact for a standalone
// buffer.
func VerifyFrame(buf []byte, schema *Schema) (Span, error) {
	return Walk(buf, schema, nil)
}

// VerifyExact verifies one standalone frame and rejects trailing bytes.
func VerifyExact(buf []byte, schema *Schema) (Span, error) {
	span, err := VerifyFrame(buf, schema)
	if err != nil {
		return Span{}, err
	}
	if span.End != len(buf) {
		return Span{}, violation(ErrTrailing, CodeTrailing, span.End, "frame ends at %d but buffer has %d bytes", span.End, len(buf))
	}
	return span, nil
}

// Walk validates buf and optionally delivers field/group/variable events.
// The returned Span.End is the first byte after the complete frame.
func Walk(buf []byte, schema *Schema, visitor Visitor) (Span, error) {
	if schema == nil {
		return Span{}, violation(ErrInvalidArgument, CodeSchema, 0, "nil schema")
	}
	if err := schema.Compile(); err != nil {
		return Span{}, err
	}
	header, err := ReadHeader(buf)
	if err != nil {
		return Span{}, err
	}
	template, err := schema.TemplateForHeader(header)
	if err != nil {
		return Span{}, err
	}
	if int(header.BlockLength) != template.RootBlockLength {
		return Span{}, violation(
			ErrBlockLength, CodeBlockLength, 0,
			"root blockLength=%d conflicts with template %d contract=%d",
			header.BlockLength, template.ID, template.RootBlockLength,
		)
	}

	rootStart := HeaderSize
	rootEnd, ok := addInt(rootStart, template.RootBlockLength)
	if !ok || rootEnd < rootStart || rootEnd > len(buf) {
		return Span{}, violation(
			ErrTruncated, CodeTruncated, rootStart,
			"root block requires %d bytes at offset %d, buffer has %d",
			template.RootBlockLength, rootStart, len(buf)-rootStart,
		)
	}
	rootBlock := buf[rootStart:rootEnd]

	if visitor != nil {
		if err := visitor.Header(header); err != nil {
			return Span{}, err
		}
	}
	if err := visitFields(0, template.Fields, rootBlock, visitor); err != nil {
		return Span{}, err
	}

	pos := rootEnd
	pos, err = walkGroupList(1, template.Groups, rootBlock, rootStart, buf, pos, schema.MaxDepth, visitor)
	if err != nil {
		return Span{}, err
	}
	pos, err = walkVarList(0, template.Data, buf, pos, visitor)
	if err != nil {
		return Span{}, err
	}

	return Span{Header: header, Template: template, Start: 0, End: pos}, nil
}

// Split strictly partitions a concatenated byte stream into schema frames.
// The returned Frame.Bytes slices alias data and concatenate exactly to data.
func (s *Schema) Split(data []byte) ([]Frame, error) {
	if s == nil {
		return nil, violation(ErrInvalidArgument, CodeSchema, 0, "nil schema")
	}
	if err := s.Compile(); err != nil {
		return nil, err
	}
	frames := make([]Frame, 0)
	pos := 0
	for pos < len(data) {
		span, err := Walk(data[pos:], s, nil)
		if err != nil {
			return frames, fmt.Errorf("split frame at absolute byte %d: %w", pos, err)
		}
		frameEnd := pos + span.End
		frames = append(frames, Frame{
			Header:   span.Header,
			Template: span.Template,
			Bytes:    data[pos:frameEnd],
			Start:    pos,
			End:      frameEnd,
		})
		pos = frameEnd
	}
	return frames, nil
}

func visitFields(depth int, fields []Field, block []byte, visitor Visitor) error {
	if visitor == nil {
		return nil
	}
	for _, field := range fields {
		size := field.Type.EncodedSize()
		if field.Offset < 0 || size <= 0 || field.Offset+size > len(block) {
			return violation(ErrBlockLength, CodeBlockLength, field.Offset, "field %s is outside its compiled block", field.Name)
		}
		raw := block[field.Offset : field.Offset+size]
		if err := visitor.Field(depth, field, raw); err != nil {
			return err
		}
	}
	return nil
}

func walkGroupList(
	level int,
	groups []*Group,
	parentBlock []byte,
	parentBase int,
	buf []byte,
	pos int,
	maxDepth int,
	visitor Visitor,
) (int, error) {
	for _, group := range groups {
		if group == nil {
			return pos, violation(ErrInvalidArgument, CodeDimension, parentBase, "nil group")
		}
		if level > maxDepth {
			return pos, violation(ErrDepth, CodeDepth, pos, "group %s reaches depth %d > %d", group.Name, level, maxDepth)
		}
		dimensionOffset := group.HeaderOffset
		dimensionSize := group.DimensionSize
		if dimensionOffset < 0 || dimensionSize <= 0 ||
			dimensionOffset+dimensionSize > len(parentBlock) {
			return pos, violation(
				ErrTruncated, CodeDimension, parentBase+maxInt(dimensionOffset, 0),
				"dimension header for group %s is outside parent block", group.Name,
			)
		}
		dimension := parentBlock[dimensionOffset : dimensionOffset+dimensionSize]
		wireBlockLength := readUint16(dimension[0:2])
		count, err := readWidth(group.CountWidth, dimension[2:])
		if err != nil {
			return pos, err
		}
		if int(wireBlockLength) != group.BlockLength {
			return pos, violation(
				ErrBlockLength, CodeBlockLength, parentBase+dimensionOffset,
				"group %s wire blockLength=%d conflicts with contract=%d",
				group.Name, wireBlockLength, group.BlockLength,
			)
		}

		fixedTotal, ok := mulUint64(count, uint64(group.BlockLength))
		if !ok {
			return pos, violation(ErrOverflow, CodeOverflow, pos, "group %s count*blockLength overflow", group.Name)
		}
		minimumEnd, ok := addUint64(uint64(pos), fixedTotal)
		if !ok || minimumEnd > uint64(len(buf)) {
			return pos, violation(
				ErrDimension, CodeDimension, pos,
				"group %s count=%d and blockLength=%d require at least %d fixed bytes, available %d",
				group.Name, count, group.BlockLength, fixedTotal, len(buf)-pos,
			)
		}

		if visitor != nil {
			if err := visitor.Group(level, group, count); err != nil {
				return pos, err
			}
		}

		for index := uint64(0); index < count; index++ {
			if group.BlockLength > len(buf)-pos {
				return pos, violation(
					ErrTruncated, CodeTruncated, pos,
					"group %s entry %d fixed block needs %d bytes", group.Name, index, group.BlockLength,
				)
			}
			entryStart := pos
			entryBlock := buf[entryStart : entryStart+group.BlockLength]
			if visitor != nil {
				if err := visitor.Entry(level, group, index); err != nil {
					return pos, err
				}
			}
			if err := visitFields(level, group.Fields, entryBlock, visitor); err != nil {
				return pos, err
			}

			tailPos := entryStart + group.BlockLength
			tailPos, err = walkGroupList(
				level+1, group.Groups, entryBlock, entryStart,
				buf, tailPos, maxDepth, visitor,
			)
			if err != nil {
				return pos, err
			}
			tailPos, err = walkVarList(level, group.Data, buf, tailPos, visitor)
			if err != nil {
				return pos, err
			}
			pos = tailPos

			if visitor != nil {
				if err := visitor.EntryEnd(level, group, index); err != nil {
					return pos, err
				}
			}
		}
	}
	return pos, nil
}

func walkVarList(
	depth int,
	data []VarData,
	buf []byte,
	pos int,
	visitor Visitor,
) (int, error) {
	for _, item := range data {
		width := int(item.LengthWidth)
		if width <= 0 || pos < 0 || width > len(buf)-pos {
			return pos, violation(ErrTruncated, CodeVarData, pos, "variable %s length prefix needs %d bytes", item.Name, width)
		}
		length, err := readWidth(item.LengthWidth, buf[pos:pos+width])
		if err != nil {
			return pos, err
		}
		dataStart := pos + width
		dataEnd64, ok := addUint64(uint64(dataStart), length)
		if !ok || dataEnd64 > uint64(len(buf)) {
			return pos, violation(
				ErrVarData, CodeVarData, pos,
				"variable %s length=%d ends beyond frame/buffer boundary %d",
				item.Name, length, len(buf),
			)
		}
		dataEnd := int(dataEnd64)
		raw := buf[dataStart:dataEnd]
		if visitor != nil {
			if err := visitor.VarData(depth, item, raw); err != nil {
				return pos, err
			}
		}
		pos = dataEnd
	}
	return pos, nil
}

func maxInt(a, b int) int {
	if a > b {
		return a
	}
	return b
}
