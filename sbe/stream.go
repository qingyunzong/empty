package sbe

import (
	"errors"
	"io"
	"math"
)

// StreamInfo describes a frame consumed by StreamDecoder.VerifyNext.
type StreamInfo struct {
	Header       Header
	Template     *Template
	FrameBytes   int64
	Entries      int
	VarDataBytes int64
}

// StreamDecoder verifies a concatenated SBE stream from an io.Reader without
// buffering a complete frame. Fixed blocks are at most uint16 bytes and are
// reused; variable data is drained through a small scratch buffer.
type StreamDecoder struct {
	r             io.Reader
	schema        *Schema
	block         []byte
	prefix        [4]byte
	scratch       []byte
	maxGroupCount uint64
	frameBytes    int64
	varDataBytes  int64
	groupEvents   int
}

// NewStreamDecoder creates a streaming verifier. The decoder is not safe for
// concurrent use; create one per goroutine or synchronize access.
func NewStreamDecoder(r io.Reader, schema *Schema) *StreamDecoder {
	return &StreamDecoder{
		r:             r,
		schema:        schema,
		scratch:       make([]byte, 32*1024),
		maxGroupCount: DefaultMaxGroupCount,
	}
}

// SetMaxGroupCount changes the fail-fast per-dimension count cap. Zero keeps
// the default safety cap.
func (d *StreamDecoder) SetMaxGroupCount(limit uint64) {
	if limit == 0 {
		limit = DefaultMaxGroupCount
	}
	d.maxGroupCount = limit
}

// Reset attaches a new reader and reuses all internal buffers.
func (d *StreamDecoder) Reset(r io.Reader) {
	d.r = r
	d.frameBytes = 0
	d.varDataBytes = 0
	d.groupEvents = 0
}

// VerifyNext consumes and verifies exactly one frame. At a clean header
// boundary it returns io.EOF. Partial headers and all wire violations return
// a *Violation wrapping the appropriate sentinel.
func (d *StreamDecoder) VerifyNext() (StreamInfo, error) {
	if d == nil || d.schema == nil {
		return StreamInfo{}, violation(ErrInvalidArgument, CodeSchema, 0, "nil stream decoder or schema")
	}
	if err := d.schema.Compile(); err != nil {
		return StreamInfo{}, err
	}
	d.frameBytes = 0
	d.varDataBytes = 0
	d.groupEvents = 0

	var headerBytes [HeaderSize]byte
	n, err := io.ReadFull(d.r, headerBytes[:])
	if err != nil {
		if errors.Is(err, io.EOF) && n == 0 {
			return StreamInfo{}, io.EOF
		}
		return StreamInfo{}, violation(ErrTruncated, CodeHeader, int(d.frameBytes), "header read: %v", err)
	}
	d.frameBytes += int64(n)
	header := Header{
		BlockLength: readUint16(headerBytes[0:2]),
		TemplateID:  readUint16(headerBytes[2:4]),
		SchemaID:    readUint16(headerBytes[4:6]),
		Version:     readUint16(headerBytes[6:8]),
	}
	template, err := d.schema.TemplateForHeader(header)
	if err != nil {
		return StreamInfo{}, err
	}
	if int(header.BlockLength) != template.RootBlockLength {
		return StreamInfo{}, violation(
			ErrBlockLength, CodeBlockLength, 0,
			"root blockLength=%d conflicts with contract=%d",
			header.BlockLength, template.RootBlockLength,
		)
	}

	rootBlock, err := d.readBlock(template.RootBlockLength)
	if err != nil {
		return StreamInfo{}, err
	}
	rootDims, err := parseDimensions(template.Groups, rootBlock, d.maxGroupCount)
	if err != nil {
		return StreamInfo{}, err
	}
	if err := d.walkGroupDims(1, rootDims); err != nil {
		return StreamInfo{}, err
	}
	if err := d.skipVarList(template.Data); err != nil {
		return StreamInfo{}, err
	}

	return StreamInfo{
		Header:       header,
		Template:     template,
		FrameBytes:   d.frameBytes,
		Entries:      d.groupEvents,
		VarDataBytes: d.varDataBytes,
	}, nil
}

// VerifyStream verifies every frame until EOF and returns the frame count.
func VerifyStream(r io.Reader, schema *Schema) (int, error) {
	decoder := NewStreamDecoder(r, schema)
	count := 0
	for {
		_, err := decoder.VerifyNext()
		if errors.Is(err, io.EOF) {
			return count, nil
		}
		if err != nil {
			return count, err
		}
		count++
	}
}

type streamDimension struct {
	group       *Group
	blockLength uint16
	count       uint64
}

func parseDimensions(groups []*Group, parentBlock []byte, maxCount uint64) ([]streamDimension, error) {
	dimensions := make([]streamDimension, 0, len(groups))
	for _, group := range groups {
		if group == nil {
			return nil, violation(ErrInvalidArgument, CodeDimension, 0, "nil group")
		}
		offset := group.HeaderOffset
		size := group.DimensionSize
		if offset < 0 || size <= 0 || offset+size > len(parentBlock) {
			return nil, violation(ErrTruncated, CodeDimension, offset, "dimension for %s is outside parent block", group.Name)
		}
		dimension := parentBlock[offset : offset+size]
		wireBlockLength := readUint16(dimension[0:2])
		count, err := readWidth(group.CountWidth, dimension[2:])
		if err != nil {
			return nil, err
		}
		if int(wireBlockLength) != group.BlockLength {
			return nil, violation(
				ErrBlockLength, CodeBlockLength, offset,
				"group %s blockLength=%d conflicts with contract=%d",
				group.Name, wireBlockLength, group.BlockLength,
			)
		}
		if count > maxCount {
			return nil, violation(
				ErrDimension, CodeDimension, offset+2,
				"group %s count=%d exceeds streaming safety cap=%d", group.Name, count, maxCount,
			)
		}
		dimensions = append(dimensions, streamDimension{group: group, blockLength: wireBlockLength, count: count})
	}
	return dimensions, nil
}

func (d *StreamDecoder) walkGroupDims(level int, dimensions []streamDimension) error {
	for _, dimension := range dimensions {
		if level > d.schema.MaxDepth {
			return violation(ErrDepth, CodeDepth, int(d.frameBytes), "group %s exceeds depth %d", dimension.group.Name, d.schema.MaxDepth)
		}
		if err := d.walkGroup(level, dimension); err != nil {
			return err
		}
	}
	return nil
}

func (d *StreamDecoder) walkGroup(level int, dimension streamDimension) error {
	group := dimension.group
	for index := uint64(0); index < dimension.count; index++ {
		d.groupEvents++
		entryBlock, err := d.readBlock(group.BlockLength)
		if err != nil {
			return err
		}
		childDimensions, err := parseDimensions(group.Groups, entryBlock, d.maxGroupCount)
		if err != nil {
			return err
		}
		if err := d.walkGroupDims(level+1, childDimensions); err != nil {
			return err
		}
		if err := d.skipVarList(group.Data); err != nil {
			return err
		}
	}
	return nil
}

func (d *StreamDecoder) skipVarList(items []VarData) error {
	for _, item := range items {
		length, err := d.readLength(item.LengthWidth)
		if err != nil {
			return err
		}
		d.varDataBytes += int64(length)
		if err := d.discardBytes(length); err != nil {
			return err
		}
	}
	return nil
}

func (d *StreamDecoder) readLength(width CountWidth) (uint64, error) {
	size := int(width)
	if _, err := io.ReadFull(d.r, d.prefix[:size]); err != nil {
		return 0, violation(ErrTruncated, CodeVarData, int(d.frameBytes), "length prefix for variable data: %v", err)
	}
	d.frameBytes += int64(size)
	return readWidth(width, d.prefix[:size])
}

func (d *StreamDecoder) readBlock(size int) ([]byte, error) {
	if size < 0 || size > math.MaxUint16 {
		return nil, violation(ErrOverflow, CodeBlockLength, int(d.frameBytes), "invalid block size %d", size)
	}
	if cap(d.block) < size {
		d.block = make([]byte, size)
	}
	block := d.block[:size]
	if _, err := io.ReadFull(d.r, block); err != nil {
		return nil, violation(ErrTruncated, CodeTruncated, int(d.frameBytes), "fixed block of %d bytes: %v", size, err)
	}
	d.frameBytes += int64(size)
	return block, nil
}

func (d *StreamDecoder) discardBytes(length uint64) error {
	buffer := d.scratch
	for remaining := length; remaining > 0; {
		chunk := uint64(len(buffer))
		if remaining < chunk {
			chunk = remaining
		}
		if _, err := io.ReadFull(d.r, buffer[:chunk]); err != nil {
			return violation(ErrTruncated, CodeVarData, int(d.frameBytes), "variable data payload (%d bytes declared): %v", length, err)
		}
		d.frameBytes += int64(chunk)
		remaining -= chunk
	}
	return nil
}
