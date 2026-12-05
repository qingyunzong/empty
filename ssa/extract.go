package ssa

import (
	"encoding/json"
	"fmt"
	"sort"
)

// ListKind describes how an array should be interpreted during extraction.
type ListKind int

const (
	// ListAtomic treats the whole array as one scalar field value.
	ListAtomic ListKind = iota
	// ListKeyed locates map elements through one or more key fields (k:).
	ListKeyed
	// ListSet locates primitive elements through their values (v:).
	ListSet
)

// ExtractOption configures an Extractor.
type ExtractOption func(*Extractor)

// WithListKey declares an associative list at the given canonical field path
// and the field(s) that form its element key.
func WithListKey(fieldPath string, keyFields ...string) ExtractOption {
	return func(extractor *Extractor) {
		extractor.ListKeys[normalizePolicyPath(fieldPath)] = append([]string{}, keyFields...)
	}
}

// WithSetList declares a primitive set list at the given canonical field path.
func WithSetList(fieldPath string) ExtractOption {
	return func(extractor *Extractor) {
		extractor.SetLists[normalizePolicyPath(fieldPath)] = true
	}
}

// WithAtomicList declares an array whose entire value is one atomic field.
// Element-level k: or v: paths are not extracted.
func WithAtomicList(fieldPath string) ExtractOption {
	return func(extractor *Extractor) {
		extractor.AtomicLists[normalizePolicyPath(fieldPath)] = true
	}
}

// Extractor converts a partial JSON-like object into an ApplySet.
type Extractor struct {
	ListKeys        map[string][]string
	SetLists        map[string]bool
	AtomicLists     map[string]bool
	AutoDetectLists bool
}

// NewExtractor creates an extractor with automatic list detection enabled.
func NewExtractor(options ...ExtractOption) *Extractor {
	extractor := &Extractor{
		ListKeys:        make(map[string][]string),
		SetLists:        make(map[string]bool),
		AtomicLists:     make(map[string]bool),
		AutoDetectLists: true,
	}
	for _, option := range options {
		option(extractor)
	}
	return extractor
}

// ApplySet is the structured ownership set and leaf writes extracted from one
// manager's Apply payload.
type ApplySet struct {
	Fields *FieldSet
	Writes []Write
}

// Write is one terminal value declaration at a structured path.
type Write struct {
	Path  FieldPath
	Value any
}

// Extract traverses a partial object and returns all declared path nodes plus
// terminal writes. Map keys are traversed in sorted order for deterministic
// output.
func (e *Extractor) Extract(input any) (*ApplySet, error) {
	if e == nil {
		e = NewExtractor()
	}
	normalized := normalizeValue(input)
	result := &ApplySet{Fields: NewFieldSet()}

	root, ok := normalized.(map[string]any)
	if !ok {
		if normalized == nil {
			return nil, fmt.Errorf("ssa: partial object must not be nil")
		}
		return nil, fmt.Errorf("ssa: partial object must be a JSON object, got %T", input)
	}

	for _, key := range sortedMapKeys(root) {
		path := NewPath(Field(key))
		result.Fields.Add(path)
		if err := e.walk(path, root[key], result); err != nil {
			return nil, err
		}
	}

	sort.SliceStable(result.Writes, func(i, j int) bool {
		return result.Writes[i].Path.String() < result.Writes[j].Path.String()
	})
	return result, nil
}

func (e *Extractor) walk(prefix FieldPath, value any, result *ApplySet) error {
	switch typed := value.(type) {
	case map[string]any:
		for _, key := range sortedMapKeys(typed) {
			path := append(prefix.Clone(), Field(key))
			result.Fields.Add(path)
			if err := e.walk(path, typed[key], result); err != nil {
				return err
			}
		}
		return nil

	case []any:
		kind, keyFields, err := e.classifyList(prefix, typed)
		if err != nil {
			return err
		}

		switch kind {
		case ListKeyed:
			for _, element := range typed {
				elementMap, ok := element.(map[string]any)
				if !ok {
					return fmt.Errorf("ssa: keyed list at %s contains non-object element %T", prefix, element)
				}
				selector := make(map[string]any, len(keyFields))
				for _, keyField := range keyFields {
					keyValue, exists := elementMap[keyField]
					if !exists {
						return fmt.Errorf("ssa: keyed list at %s is missing key field %q", prefix, keyField)
					}
					selector[keyField] = keyValue
				}

				elementPath := append(prefix.Clone(), Key(selector))
				result.Fields.Add(elementPath)
				for _, fieldName := range sortedMapKeys(elementMap) {
					fieldPath := append(elementPath.Clone(), Field(fieldName))
					result.Fields.Add(fieldPath)
					if err := e.walk(fieldPath, elementMap[fieldName], result); err != nil {
						return err
					}
				}
			}
			return nil

		case ListSet:
			for _, element := range typed {
				valuePath := append(prefix.Clone(), Value(element))
				result.Fields.Add(valuePath)
				result.Writes = append(result.Writes, Write{Path: valuePath, Value: element})
			}
			return nil

		case ListAtomic:
			result.Writes = append(result.Writes, Write{Path: prefix.Clone(), Value: typed})
			return nil
		}
		return nil

	default:
		result.Writes = append(result.Writes, Write{Path: prefix.Clone(), Value: value})
		return nil
	}
}

func (e *Extractor) classifyList(path FieldPath, list []any) (ListKind, []string, error) {
	canonical := path.String()
	if keyFields, ok := e.ListKeys[canonical]; ok {
		return ListKeyed, append([]string{}, keyFields...), nil
	}
	if e.SetLists[canonical] {
		return ListSet, nil, nil
	}
	if e.AtomicLists[canonical] {
		return ListAtomic, nil, nil
	}
	if !e.AutoDetectLists {
		return ListAtomic, nil, nil
	}

	if len(list) == 0 {
		return ListAtomic, nil, nil
	}

	allObjects := true
	allScalars := true
	for _, element := range list {
		_, isMap := element.(map[string]any)
		if !isMap {
			allObjects = false
		}
		if !isScalarValue(element) {
			allScalars = false
		}
	}

	if allScalars {
		return ListSet, nil, nil
	}
	if allObjects {
		if keyFields := inferNameKey(list); len(keyFields) > 0 {
			return ListKeyed, keyFields, nil
		}
	}
	return ListAtomic, nil, nil
}

func inferNameKey(list []any) []string {
	for _, element := range list {
		elementMap, ok := element.(map[string]any)
		if !ok {
			return nil
		}
		name, ok := elementMap["name"].(string)
		if !ok || name == "" {
			return nil
		}
	}
	return []string{"name"}
}

func isScalarValue(value any) bool {
	if value == nil {
		return true
	}
	switch value.(type) {
	case string, bool,
		int, int8, int16, int32, int64,
		uint, uint8, uint16, uint32, uint64,
		float32, float64, json.Number:
		return true
	default:
		return false
	}
}

func sortedMapKeys(object map[string]any) []string {
	keys := make([]string, 0, len(object))
	for key := range object {
		keys = append(keys, key)
	}
	sort.Strings(keys)
	return keys
}

func normalizePolicyPath(text string) string {
	path, err := ParsePath(text)
	if err != nil {
		return text
	}
	return path.String()
}
