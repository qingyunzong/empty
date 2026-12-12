package ply

import (
	"bytes"
	"io"
	"math"
	"strconv"
	"strings"
)

const (
	// ioBufferSize is the per-codec read/write buffer width. Together with
	// maxHeaderBytes it keeps resident buffering well under 256 KiB.
	ioBufferSize = 32 * 1024

	// maxHeaderBytes bounds how much header text a stream may contain.
	maxHeaderBytes = 128 * 1024
)

// streamReader is a single-buffer reader supporting byte reads and bulk
// reads without dropping buffered data. It owns no shared state.
type streamReader struct {
	r   io.Reader
	buf [ioBufferSize]byte
	lo  int
	hi  int
}

func (s *streamReader) fill() error {
	if s.lo < s.hi {
		return nil
	}
	n, err := s.r.Read(s.buf[:])
	s.lo = 0
	s.hi = n
	if n == 0 && err == nil {
		return io.ErrNoProgress
	}
	return err
}

func (s *streamReader) ReadByte() (byte, error) {
	if s.lo >= s.hi {
		if err := s.fill(); err != nil {
			return 0, err
		}
	}
	b := s.buf[s.lo]
	s.lo++
	return b, nil
}

func (s *streamReader) Read(p []byte) (int, error) {
	if len(p) == 0 {
		return 0, nil
	}
	if s.lo >= s.hi {
		return s.r.Read(p)
	}
	n := copy(p, s.buf[s.lo:s.hi])
	s.lo += n
	return n, nil
}

// readFull fills p exactly, translating any short read into ErrTruncated.
func (s *streamReader) readFull(p []byte) error {
	_, err := io.ReadFull(s, p)
	return classifyRead(err)
}

// readHeader consumes exactly the header portion of the stream and leaves
// the reader positioned at the first body byte.
func readHeader(r io.Reader) (*Header, *streamReader, error) {
	sr, ok := r.(*streamReader)
	if !ok {
		sr = &streamReader{r: r}
	}

	var header bytes.Buffer
	var sawEndHeader bool
	for total := 0; ; total++ {
		if total > maxHeaderBytes {
			return nil, nil, malformed("header exceeds %d bytes", maxHeaderBytes)
		}
		if sr.lo >= sr.hi {
			if err := sr.fill(); err != nil {
				if err == io.EOF {
					return nil, nil, truncated("header ended before end_header")
				}
				return nil, nil, err
			}
		}
		b, err := sr.ReadByte()
		if err != nil {
			if err == io.EOF {
				return nil, nil, truncated("header ended before end_header")
			}
			return nil, nil, err
		}
		header.WriteByte(b)
		if b == '\n' {
			all := header.Bytes()
			start := bytes.LastIndexByte(all[:len(all)-1], '\n') + 1
			line := all[start:]
			line = bytes.TrimSuffix(line, []byte("\n"))
			line = bytes.TrimSuffix(line, []byte("\r"))
			if bytes.Equal(line, []byte("end_header")) {
				sawEndHeader = true
				break
			}
		}
	}
	if !sawEndHeader {
		return nil, nil, malformed("header missing end_header")
	}

	// A UTF-8 BOM conflicts with the literal "ply" magic and is rejected.
	raw := header.Bytes()
	if bytes.HasPrefix(raw, []byte{0xEF, 0xBB, 0xBF}) {
		return nil, nil, malformed("unexpected byte order mark before PLY magic")
	}

	h, err := parseHeaderText(raw)
	if err != nil {
		return nil, nil, err
	}
	if err := validateHeader(h); err != nil {
		return nil, nil, err
	}
	return h, sr, nil
}

func parseHeaderText(raw []byte) (*Header, error) {
	h := &Header{Format: FormatUnknown}
	seenFormat := false
	elementNames := make(map[string]struct{})

	for lineNo := 1; ; lineNo++ {
		line, rest := nextLine(raw)
		raw = rest
		tokens := bytes.Fields(line)
		if len(tokens) == 0 {
			return nil, malformed("blank header line or missing end_header at line %d", lineNo)
		}

		keyword := string(tokens[0])
		if lineNo == 1 {
			if keyword != "ply" || len(tokens) != 1 {
				return nil, malformed("missing PLY magic on first line")
			}
			if len(rest) == 0 {
				return nil, malformed("header missing end_header")
			}
			continue
		}

		switch keyword {
		case "format":
			if len(tokens) != 3 || seenFormat {
				return nil, malformed("invalid or repeated format declaration")
			}
			switch string(tokens[1]) {
			case "binary_little_endian":
				h.Format = FormatBinaryLittleEndian
			case "binary_big_endian":
				h.Format = FormatBinaryBigEndian
			case "ascii":
				h.Format = FormatUnknown
			default:
				return nil, malformed("unknown PLY format %q", tokens[1])
			}
			h.Version = string(tokens[2])
			seenFormat = true

		case "comment":
			h.Comments = append(h.Comments, joinRest(tokens[1:]))

		case "obj_info":
			h.ObjInfo = append(h.ObjInfo, joinRest(tokens[1:]))

		case "element":
			if len(tokens) != 3 {
				return nil, malformed("element declaration needs a name and count")
			}
			name := string(tokens[1])
			if name == "" {
				return nil, malformed("empty element name")
			}
			if _, dup := elementNames[name]; dup {
				return nil, malformed("duplicate element %q", name)
			}
			count, err := strconv.ParseUint(string(tokens[2]), 10, 64)
			if err != nil {
				return nil, malformed("invalid element count %q", tokens[2])
			}
			elementNames[name] = struct{}{}
			h.Elements = append(h.Elements, Element{Name: name, Count: count})

		case "property":
			elem, err := currentElement(h, lineNo)
			if err != nil {
				return nil, err
			}
			prop, err := parseProperty(tokens, elem)
			if err != nil {
				return nil, err
			}
			elem.Properties = append(elem.Properties, prop)

		case "end_header":
			if len(tokens) != 1 {
				return nil, malformed("end_header must not carry extra tokens")
			}
			if !seenFormat {
				return nil, malformed("missing format declaration")
			}
			return h, nil

		default:
			return nil, malformed("unknown header keyword %q", keyword)
		}

		if len(rest) == 0 {
			return nil, malformed("header missing end_header")
		}
	}
}

func nextLine(raw []byte) (line, rest []byte) {
	idx := bytes.IndexByte(raw, '\n')
	if idx < 0 {
		return raw, nil
	}
	line = raw[:idx]
	if len(line) > 0 && line[len(line)-1] == '\r' {
		line = line[:len(line)-1]
	}
	return line, raw[idx+1:]
}

func currentElement(h *Header, lineNo int) (*Element, error) {
	if len(h.Elements) == 0 {
		return nil, malformed("property declared before any element at line %d", lineNo)
	}
	return &h.Elements[len(h.Elements)-1], nil
}

func parseProperty(tokens [][]byte, elem *Element) (Property, error) {
	prop := Property{CountType: TypeInvalid}

	if string(tokens[1]) == "list" {
		if len(tokens) != 5 {
			return Property{}, malformed("list property needs count type, item type and name")
		}
		prop.IsList = true
		prop.CountType = parseTypeToken(tokens[2])
		prop.Type = parseTypeToken(tokens[3])
		prop.Name = string(tokens[4])
		if !prop.CountType.Valid() || !prop.Type.Valid() {
			return Property{}, malformed("invalid type in list property %q", prop.Name)
		}
		if prop.CountType == TypeFloat || prop.CountType == TypeDouble {
			return Property{}, malformed("list count type must be an integer for %q", prop.Name)
		}
	} else {
		if len(tokens) != 3 {
			return Property{}, malformed("scalar property needs type and name")
		}
		prop.Type = parseTypeToken(tokens[1])
		prop.Name = string(tokens[2])
		if !prop.Type.Valid() {
			return Property{}, malformed("invalid scalar type for %q", prop.Name)
		}
	}

	if prop.Name == "" {
		return Property{}, malformed("empty property name in element %q", elem.Name)
	}
	for _, existing := range elem.Properties {
		if existing.Name == prop.Name {
			return Property{}, malformed("duplicate property %q in element %q", prop.Name, elem.Name)
		}
	}
	return prop, nil
}

func parseTypeToken(token []byte) ScalarType {
	switch string(token) {
	case "char", "int8":
		return TypeChar
	case "uchar", "uint8":
		return TypeUChar
	case "short", "int16":
		return TypeShort
	case "ushort", "uint16":
		return TypeUShort
	case "int", "int32":
		return TypeInt
	case "uint", "uint32":
		return TypeUInt
	case "float", "float32":
		return TypeFloat
	case "double", "float64":
		return TypeDouble
	default:
		return TypeInvalid
	}
}

func joinRest(tokens [][]byte) string {
	if len(tokens) == 0 {
		return ""
	}
	return string(bytes.Join(tokens, []byte{' '}))
}

func validateHeader(h *Header) error {
	if _, ok := h.Format.byteOrder(); !ok {
		return unsupported("ascii PLY is not supported by the binary codec")
	}

	for _, elem := range h.Elements {
		fixed, err := elementFixedSize(elem)
		if err != nil {
			return err
		}
		if _, overflow := mulOverflow(fixed, elem.Count); overflow {
			return overflowErr("element %q block size", elem.Name)
		}
	}
	return nil
}

// elementFixedSize returns the per-record width contributed by scalar
// properties and every list count field.
func elementFixedSize(elem Element) (uint64, error) {
	var total uint64
	for _, prop := range elem.Properties {
		width := uint64(prop.Type.Size())
		if prop.IsList {
			width = uint64(prop.CountType.Size())
		}
		sum := total + width
		if sum < total {
			return 0, overflowErr("element %q record size", elem.Name)
		}
		total = sum
	}
	return total, nil
}

func mulOverflow(a, b uint64) (uint64, bool) {
	if b != 0 && a > math.MaxUint64/b {
		return 0, true
	}
	return a * b, false
}

// encodeHeader renders a validated header in canonical PLY text form.
func encodeHeader(h *Header) ([]byte, error) {
	if err := validateHeader(h); err != nil {
		return nil, err
	}

	var b bytes.Buffer
	b.WriteString("ply\n")
	b.WriteString("format " + h.Format.String() + " ")
	if h.Version == "" {
		b.WriteString("1.0")
	} else {
		if strings.ContainsAny(h.Version, " \t\r\n") {
			return nil, malformed("invalid PLY version token %q", h.Version)
		}
		b.WriteString(h.Version)
	}
	b.WriteByte('\n')

	writeMeta := func(keyword, value string) error {
		if strings.ContainsAny(value, "\r\n") {
			return malformed("%s value must not contain a newline", keyword)
		}
		b.WriteString(keyword)
		if value != "" {
			b.WriteByte(' ')
			b.WriteString(value)
		}
		b.WriteByte('\n')
		return nil
	}
	for _, comment := range h.Comments {
		if err := writeMeta("comment", comment); err != nil {
			return nil, err
		}
	}
	for _, info := range h.ObjInfo {
		if err := writeMeta("obj_info", info); err != nil {
			return nil, err
		}
	}

	seenElements := make(map[string]struct{}, len(h.Elements))
	for _, elem := range h.Elements {
		if elem.Name == "" || strings.ContainsAny(elem.Name, " \t\r\n") {
			return nil, malformed("invalid element name %q", elem.Name)
		}
		if _, dup := seenElements[elem.Name]; dup {
			return nil, malformed("duplicate element %q", elem.Name)
		}
		seenElements[elem.Name] = struct{}{}

		b.WriteString("element ")
		b.WriteString(elem.Name)
		b.WriteByte(' ')
		b.WriteString(strconv.FormatUint(elem.Count, 10))
		b.WriteByte('\n')

		seenProps := make(map[string]struct{}, len(elem.Properties))
		for _, prop := range elem.Properties {
			if prop.Name == "" || strings.ContainsAny(prop.Name, " \t\r\n") {
				return nil, malformed("invalid property name %q", prop.Name)
			}
			if _, dup := seenProps[prop.Name]; dup {
				return nil, malformed("duplicate property %q", prop.Name)
			}
			seenProps[prop.Name] = struct{}{}

			if prop.IsList {
				if !prop.CountType.Valid() || !prop.Type.Valid() {
					return nil, malformed("invalid type for property %q", prop.Name)
				}
				b.WriteString("property list ")
				b.WriteString(prop.CountType.String())
				b.WriteByte(' ')
				b.WriteString(prop.Type.String())
			} else {
				if !prop.Type.Valid() {
					return nil, malformed("invalid type for property %q", prop.Name)
				}
				b.WriteString("property ")
				b.WriteString(prop.Type.String())
			}
			b.WriteByte(' ')
			b.WriteString(prop.Name)
			b.WriteByte('\n')
		}
	}

	b.WriteString("end_header\n")
	return b.Bytes(), nil
}
