package ssa

import (
	"encoding/json"
	"fmt"
	"math/big"
	"reflect"
	"strings"
)

// SegmentKind identifies the kind of one structured SSA path segment.
type SegmentKind string

const (
	// FieldSegment is a ordinary object field, encoded as f:<name>.
	FieldSegment SegmentKind = "f"
	// KeySegment locates one element of an associative list, encoded as k:<json-key>.
	KeySegment SegmentKind = "k"
	// ValueSegment locates one scalar element of a primitive set, encoded as v:<json-value>.
	ValueSegment SegmentKind = "v"
)

// Segment is one element of a FieldPath. Exactly one of Field, Key or Value is meaningful.
type Segment struct {
	Kind  SegmentKind
	Field string
	Key   map[string]any
	Value any
}

// Field creates an ordinary field segment.
func Field(name string) Segment {
	return Segment{Kind: FieldSegment, Field: name}
}

// Key creates an associative-list key segment. The selector is copied and
// canonicalized when the path is rendered.
func Key(selector map[string]any) Segment {
	copied := make(map[string]any, len(selector))
	for name, value := range selector {
		copied[name] = value
	}
	return Segment{Kind: KeySegment, Key: copied}
}

// Value creates a primitive set value segment.
func Value(value any) Segment {
	return Segment{Kind: ValueSegment, Value: value}
}

// FieldPath is an ordered sequence of structured path segments.
type FieldPath []Segment

// NewPath builds a FieldPath from segments.
func NewPath(segments ...Segment) FieldPath {
	return append(FieldPath{}, segments...)
}

// MustParsePath parses a canonical SSA path and panics on error. It is intended
// for compile-time-like test fixtures and callers that control the input.
func MustParsePath(text string) FieldPath {
	path, err := ParsePath(text)
	if err != nil {
		panic(err)
	}
	return path
}

// ParsePath parses slash-separated structured SSA path tokens.
//
// Examples:
//
//	f:spec/f:replicas
//	f:spec/f:containers/k:{"name":"app"}/f:image
//	f:spec/f:protocols/v:"tcp"
func ParsePath(text string) (FieldPath, error) {
	path := FieldPath{}
	position := 0

	for position < len(text) {
		if text[position] == '/' {
			position++
			continue
		}

		switch {
		case strings.HasPrefix(text[position:], "f:"):
			fieldStart := position + 2
			fieldEnd := nextSegmentStart(text, fieldStart)
			name := text[fieldStart:fieldEnd]
			if name == "" {
				return nil, fmt.Errorf("ssa: empty field segment in path %q", text)
			}
			path = append(path, Field(name))
			position = fieldEnd

		case strings.HasPrefix(text[position:], "k:"):
			key, end, err := parseJSONPrefix(text, position+2)
			if err != nil {
				return nil, fmt.Errorf("ssa: invalid key segment in %q: %w", text, err)
			}
			keyMap, ok := key.(map[string]any)
			if !ok {
				return nil, fmt.Errorf("ssa: key segment must be a JSON object in %q", text)
			}
			path = append(path, Key(keyMap))
			position = end

		case strings.HasPrefix(text[position:], "v:"):
			value, end, err := parseJSONPrefix(text, position+2)
			if err != nil {
				return nil, fmt.Errorf("ssa: invalid value segment in %q: %w", text, err)
			}
			path = append(path, Value(value))
			position = end

		default:
			return nil, fmt.Errorf("ssa: invalid path token at byte %d in %q", position, text)
		}
	}

	return path, nil
}

// String renders the path using canonical SSA-style tokens. Object keys in k
// segments and JSON values in v segments are encoded deterministically.
func (p FieldPath) String() string {
	parts := make([]string, 0, len(p))
	for _, segment := range p {
		parts = append(parts, segment.String())
	}
	return strings.Join(parts, "/")
}

// Equal reports whether two paths have structurally equal segments.
func (p FieldPath) Equal(other FieldPath) bool {
	if len(p) != len(other) {
		return false
	}
	for index := range p {
		if !p[index].Equal(other[index]) {
			return false
		}
	}
	return true
}

// Parent returns the path without its final segment.
func (p FieldPath) Parent() FieldPath {
	if len(p) == 0 {
		return nil
	}
	return append(FieldPath{}, p[:len(p)-1]...)
}

// Depth returns the number of segments.
func (p FieldPath) Depth() int {
	return len(p)
}

// Clone returns an independent copy.
func (p FieldPath) Clone() FieldPath {
	if p == nil {
		return nil
	}
	cloned := make(FieldPath, len(p))
	for index, segment := range p {
		cloned[index] = segment.Clone()
	}
	return cloned
}

// String renders one segment.
func (s Segment) String() string {
	switch s.Kind {
	case FieldSegment:
		return "f:" + s.Field
	case KeySegment:
		encoded, err := json.Marshal(s.Key)
		if err != nil {
			return "k:{}"
		}
		return "k:" + string(encoded)
	case ValueSegment:
		encoded, err := json.Marshal(s.Value)
		if err != nil {
			return "v:" + fmt.Sprint(s.Value)
		}
		return "v:" + string(encoded)
	default:
		return ""
	}
}

// Equal reports structural equality, including numeric equivalence and
// order-independent key objects.
func (s Segment) Equal(other Segment) bool {
	if s.Kind != other.Kind || s.Field != other.Field {
		return false
	}
	return ValuesEqual(s.Key, other.Key) && ValuesEqual(s.Value, other.Value)
}

// Clone returns an independent segment copy.
func (s Segment) Clone() Segment {
	clone := s
	if s.Key != nil {
		clone.Key = make(map[string]any, len(s.Key))
		for key, value := range s.Key {
			clone.Key[key] = cloneValue(value)
		}
	}
	if s.Value != nil {
		clone.Value = cloneValue(s.Value)
	}
	return clone
}

func nextSegmentStart(text string, start int) int {
	end := len(text)
	for _, marker := range []string{"/f:", "/k:", "/v:"} {
		if relative := strings.Index(text[start:], marker); relative >= 0 {
			if candidate := start + relative; candidate < end {
				end = candidate
			}
		}
	}
	return end
}

func parseJSONPrefix(text string, start int) (any, int, error) {
	end, err := jsonValueEnd(text, start)
	if err != nil {
		return nil, 0, err
	}
	var value any
	if err := json.Unmarshal([]byte(text[start:end]), &value); err != nil {
		return nil, 0, err
	}
	return value, end, nil
}

func jsonValueEnd(text string, start int) (int, error) {
	if start >= len(text) {
		return 0, fmt.Errorf("missing JSON value")
	}
	switch text[start] {
	case '{':
		return balancedJSONEnd(text, start, '{', '}')
	case '[':
		return balancedJSONEnd(text, start, '[', ']')
	case '"':
		return quotedJSONEnd(text, start)
	default:
		end := start
		for end < len(text) && text[end] != '/' {
			end++
		}
		return end, nil
	}
}

func balancedJSONEnd(text string, start int, openByte, closeByte byte) (int, error) {
	depth := 0
	inString := false
	escaped := false
	for index := start; index < len(text); index++ {
		current := text[index]
		if inString {
			if escaped {
				escaped = false
				continue
			}
			if current == '\\' {
				escaped = true
				continue
			}
			if current == '"' {
				inString = false
			}
			continue
		}
		switch current {
		case '"':
			inString = true
		case openByte:
			depth++
		case closeByte:
			depth--
			if depth == 0 {
				return index + 1, nil
			}
		}
	}
	return 0, fmt.Errorf("unterminated JSON value")
}

func quotedJSONEnd(text string, start int) (int, error) {
	escaped := false
	for index := start + 1; index < len(text); index++ {
		current := text[index]
		if escaped {
			escaped = false
			continue
		}
		if current == '\\' {
			escaped = true
			continue
		}
		if current == '"' {
			return index + 1, nil
		}
	}
	return 0, fmt.Errorf("unterminated JSON string")
}

// ValuesEqual reports semantic equality for JSON-like Go values. Numeric
// representations such as int(1) and float64(1) are considered equal.
func ValuesEqual(left, right any) bool {
	return valuesEqual(left, right)
}

func valuesEqual(left, right any) bool {
	if left == nil || right == nil {
		return left == nil && right == nil
	}

	leftNumber, leftIsNumber := rationalNumber(left)
	rightNumber, rightIsNumber := rationalNumber(right)
	if leftIsNumber || rightIsNumber {
		return leftIsNumber && rightIsNumber && leftNumber.Cmp(rightNumber) == 0
	}

	leftValue := reflect.ValueOf(left)
	rightValue := reflect.ValueOf(right)

	if leftValue.Kind() == reflect.Map && rightValue.Kind() == reflect.Map {
		if leftValue.Len() != rightValue.Len() {
			return false
		}
		iter := leftValue.MapRange()
		for iter.Next() {
			rightEntry := rightValue.MapIndex(iter.Key())
			if !rightEntry.IsValid() {
				return false
			}
			if !valuesEqual(iter.Value().Interface(), rightEntry.Interface()) {
				return false
			}
		}
		return true
	}

	if (leftValue.Kind() == reflect.Slice || leftValue.Kind() == reflect.Array) &&
		(rightValue.Kind() == reflect.Slice || rightValue.Kind() == reflect.Array) {
		if leftValue.Len() != rightValue.Len() {
			return false
		}
		for index := 0; index < leftValue.Len(); index++ {
			if !valuesEqual(leftValue.Index(index).Interface(), rightValue.Index(index).Interface()) {
				return false
			}
		}
		return true
	}

	return reflect.DeepEqual(left, right)
}

func rationalNumber(value any) (*big.Rat, bool) {
	switch number := value.(type) {
	case int:
		return big.NewRat(int64(number), 1), true
	case int8:
		return big.NewRat(int64(number), 1), true
	case int16:
		return big.NewRat(int64(number), 1), true
	case int32:
		return big.NewRat(int64(number), 1), true
	case int64:
		return big.NewRat(number, 1), true
	case uint:
		return new(big.Rat).SetUint64(uint64(number)), true
	case uint8:
		return new(big.Rat).SetUint64(uint64(number)), true
	case uint16:
		return new(big.Rat).SetUint64(uint64(number)), true
	case uint32:
		return new(big.Rat).SetUint64(uint64(number)), true
	case uint64:
		return new(big.Rat).SetUint64(number), true
	case float32:
		return new(big.Rat).SetFloat64(float64(number)), true
	case float64:
		return new(big.Rat).SetFloat64(number), true
	case json.Number:
		rat, ok := new(big.Rat).SetString(number.String())
		return rat, ok
	}

	reflected := reflect.ValueOf(value)
	switch reflected.Kind() {
	case reflect.Int, reflect.Int8, reflect.Int16, reflect.Int32, reflect.Int64:
		return big.NewRat(reflected.Int(), 1), true
	case reflect.Uint, reflect.Uint8, reflect.Uint16, reflect.Uint32, reflect.Uint64:
		return new(big.Rat).SetUint64(reflected.Uint()), true
	case reflect.Float32, reflect.Float64:
		return new(big.Rat).SetFloat64(reflected.Float()), true
	default:
		return nil, false
	}
}
