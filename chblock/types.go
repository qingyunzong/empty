package chblock

import (
	"fmt"
	"strconv"
	"strings"
)

// TypeKind is the supported ClickHouse type family.
type TypeKind int

const (
	KindUnknown TypeKind = iota
	KindNothing
	KindUInt8
	KindUInt16
	KindUInt32
	KindUInt64
	KindUInt128
	KindUInt256
	KindInt8
	KindInt16
	KindInt32
	KindInt64
	KindInt128
	KindInt256
	KindFloat32
	KindFloat64
	KindBool
	KindString
	KindFixedString
	KindArray
	KindNullable
	KindLowCardinality
	KindTuple
	KindMap
)

// TypeInfo is a parsed ClickHouse type expression.
type TypeInfo struct {
	Raw    string
	Name   string
	Kind   TypeKind
	Args   []*TypeInfo
	Params []string
	Fixed  int
}

func parseType(raw string) (*TypeInfo, error) {
	raw = strings.TrimSpace(raw)
	if raw == "" {
		return nil, &ProtocolError{Code: CodeInvalidType, Err: ErrInvalidType, Message: "empty type expression"}
	}
	p := &typeParser{s: raw}
	t, err := p.parse()
	if err != nil {
		return nil, err
	}
	if p.pos != len(p.s) {
		return nil, &ProtocolError{Code: CodeInvalidType, Err: ErrInvalidType, Message: fmt.Sprintf("unparsed type suffix %q at %d", p.s[p.pos:], p.pos)}
	}
	t.Raw = raw
	return t, nil
}

type typeParser struct {
	s   string
	pos int
}

func (p *typeParser) parse() (*TypeInfo, error) {
	start := p.pos
	for p.pos < len(p.s) {
		c := p.s[p.pos]
		if isIdentByte(c) {
			p.pos++
			continue
		}
		break
	}
	name := p.s[start:p.pos]
	if name == "" {
		return nil, &ProtocolError{Code: CodeInvalidType, Err: ErrInvalidType, Message: fmt.Sprintf("expected type name at byte %d", p.pos)}
	}
	t := &TypeInfo{Raw: p.s, Name: name}
	if p.pos < len(p.s) && p.s[p.pos] == '(' {
		p.pos++
		params, args, err := p.parseArgs()
		if err != nil {
			return nil, err
		}
		t.Params = params
		t.Args = args
		if p.pos >= len(p.s) || p.s[p.pos] != ')' {
			return nil, &ProtocolError{Code: CodeInvalidType, Err: ErrInvalidType, Message: "missing closing parenthesis in " + name}
		}
		p.pos++
	}
	t.Kind = classifyType(t)
	if t.Kind == KindUnknown {
		return nil, &ProtocolError{Code: CodeUnsupportedType, Err: ErrUnsupportedType, Message: "type " + name + " is not supported by this validator"}
	}
	if t.Kind == KindFixedString {
		if len(t.Params) != 1 {
			return nil, &ProtocolError{Code: CodeInvalidType, Err: ErrInvalidType, Message: "FixedString requires one length parameter"}
		}
		n, err := strconv.Atoi(t.Params[0])
		if err != nil || n <= 0 || n > 1<<20 {
			return nil, &ProtocolError{Code: CodeInvalidType, Err: ErrInvalidType, Message: "invalid FixedString length " + t.Params[0]}
		}
		t.Fixed = n
	}
	if t.Name == "UUID" || t.Name == "IPv6" {
		t.Fixed = 16
	}
	return t, nil
}

func (p *typeParser) parseArgs() ([]string, []*TypeInfo, error) {
	var params []string
	var args []*TypeInfo
	for {
		p.skipSpace()
		if p.pos < len(p.s) && p.s[p.pos] == ')' {
			break
		}
		depth := 0
		start := p.pos
		for p.pos < len(p.s) {
			c := p.s[p.pos]
			if c == '(' {
				depth++
			} else if c == ')' {
				if depth == 0 {
					break
				}
				depth--
			} else if c == ',' && depth == 0 {
				break
			}
			p.pos++
		}
		part := strings.TrimSpace(p.s[start:p.pos])
		if part == "" {
			return nil, nil, &ProtocolError{Code: CodeInvalidType, Err: ErrInvalidType, Message: "empty type argument"}
		}
		if looksLikeType(part) {
			arg, err := parseType(part)
			if err != nil {
				return nil, nil, err
			}
			args = append(args, arg)
		} else {
			params = append(params, part)
		}
		p.skipSpace()
		if p.pos < len(p.s) && p.s[p.pos] == ',' {
			p.pos++
			continue
		}
		break
	}
	return params, args, nil
}

func (p *typeParser) skipSpace() {
	for p.pos < len(p.s) && (p.s[p.pos] == ' ' || p.s[p.pos] == '\t' || p.s[p.pos] == '\n' || p.s[p.pos] == '\r') {
		p.pos++
	}
}

func isIdentByte(c byte) bool {
	return c == '_' || c == '$' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
}

func looksLikeType(s string) bool {
	if s == "" {
		return false
	}
	first := s[0]
	if !(first >= 'A' && first <= 'Z') {
		return false
	}
	for _, c := range s {
		if c == '(' || c == ')' || c == ',' {
			return true
		}
	}
	return true
}

func classifyType(t *TypeInfo) TypeKind {
	switch t.Name {
	case "Nothing":
		return KindNothing
	case "UInt8":
		return KindUInt8
	case "UInt16":
		return KindUInt16
	case "UInt32":
		return KindUInt32
	case "UInt64":
		return KindUInt64
	case "UInt128":
		return KindUInt128
	case "UInt256":
		return KindUInt256
	case "Int8":
		return KindInt8
	case "Int16":
		return KindInt16
	case "Int32":
		return KindInt32
	case "Int64":
		return KindInt64
	case "Int128":
		return KindInt128
	case "Int256":
		return KindInt256
	case "Float32":
		return KindFloat32
	case "Float64":
		return KindFloat64
	case "Bool", "Boolean":
		return KindBool
	case "String":
		return KindString
	case "FixedString":
		return KindFixedString
	case "Array":
		return KindArray
	case "Nullable":
		return KindNullable
	case "LowCardinality":
		return KindLowCardinality
	case "Tuple":
		return KindTuple
	case "Map":
		return KindMap
	case "Date":
		return KindUInt16
	case "Date32":
		return KindInt32
	case "DateTime":
		return KindUInt32
	case "DateTime64":
		return KindInt64
	case "UUID":
		return KindFixedString
	case "IPv4":
		return KindUInt32
	case "IPv6":
		return KindFixedString
	default:
		return KindUnknown
	}
}

func fixedWidth(t TypeKind) int {
	switch t {
	case KindUInt8, KindInt8, KindBool:
		return 1
	case KindUInt16, KindInt16:
		return 2
	case KindUInt32, KindInt32, KindFloat32:
		return 4
	case KindUInt64, KindInt64, KindFloat64:
		return 8
	case KindUInt128, KindInt128:
		return 16
	case KindUInt256, KindInt256:
		return 32
	default:
		return 0
	}
}

func indexWidthCode(width int) (uint64, bool) {
	switch width {
	case 1:
		return 0, true
	case 2:
		return 1, true
	case 4:
		return 2, true
	case 8:
		return 3, true
	default:
		return 0, false
	}
}

func indexWidthFromCode(code uint64) (int, bool) {
	switch code & 0xff {
	case 0:
		return 1, true
	case 1:
		return 2, true
	case 2:
		return 4, true
	case 3:
		return 8, true
	default:
		return 0, false
	}
}

func dictionaryFitsIndex(dictionaryCount uint64, width int) bool {
	switch width {
	case 1:
		return dictionaryCount <= 1<<8
	case 2:
		return dictionaryCount <= 1<<16
	case 4:
		return dictionaryCount <= 1<<32
	case 8:
		return true
	default:
		return false
	}
}
