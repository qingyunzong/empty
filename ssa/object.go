package ssa

import (
	"fmt"
	"reflect"
)

// normalizeValue converts common Go map/slice representations into the
// map[string]any / []any shape used by the engine while preserving scalar types.
func normalizeValue(value any) any {
	if value == nil {
		return nil
	}

	reflected := reflect.ValueOf(value)
	switch reflected.Kind() {
	case reflect.Map:
		if reflected.Type().Key().Kind() != reflect.String {
			return value
		}
		result := make(map[string]any, reflected.Len())
		iterator := reflected.MapRange()
		for iterator.Next() {
			result[iterator.Key().String()] = normalizeValue(iterator.Value().Interface())
		}
		return result
	case reflect.Slice, reflect.Array:
		result := make([]any, reflected.Len())
		for index := 0; index < reflected.Len(); index++ {
			result[index] = normalizeValue(reflected.Index(index).Interface())
		}
		return result
	case reflect.Ptr, reflect.Interface:
		if reflected.IsNil() {
			return nil
		}
		return normalizeValue(reflected.Elem().Interface())
	default:
		return value
	}
}

func cloneValue(value any) any {
	switch typed := value.(type) {
	case map[string]any:
		result := make(map[string]any, len(typed))
		for key, item := range typed {
			result[key] = cloneValue(item)
		}
		return result
	case []any:
		result := make([]any, len(typed))
		for index, item := range typed {
			result[index] = cloneValue(item)
		}
		return result
	default:
		return value
	}
}

func cloneObject(object map[string]any) map[string]any {
	if object == nil {
		return map[string]any{}
	}
	cloned, ok := cloneValue(object).(map[string]any)
	if !ok || cloned == nil {
		return map[string]any{}
	}
	return cloned
}

// lookupPath returns the value at a structured path. The boolean reports path
// existence, which is distinct from a present nil value.
func lookupPath(root any, path FieldPath) (any, bool) {
	current := root
	for _, segment := range path {
		switch segment.Kind {
		case FieldSegment:
			object, ok := current.(map[string]any)
			if !ok {
				return nil, false
			}
			current, ok = object[segment.Field]
			if !ok {
				return nil, false
			}

		case KeySegment:
			list, ok := current.([]any)
			if !ok {
				return nil, false
			}
			index := findKeyElementIndex(list, segment.Key)
			if index < 0 {
				return nil, false
			}
			current = list[index]

		case ValueSegment:
			list, ok := current.([]any)
			if !ok {
				return nil, false
			}
			index := findValueIndex(list, segment.Value)
			if index < 0 {
				return nil, false
			}
			current = list[index]

		default:
			return nil, false
		}
	}
	return current, true
}

func setPath(root *any, path FieldPath, value any) error {
	if len(path) == 0 {
		*root = value
		return nil
	}

	segment := path[0]
	switch segment.Kind {
	case FieldSegment:
		object, err := asMutableMap(root)
		if err != nil {
			return err
		}
		if len(path) == 1 {
			object[segment.Field] = value
			return nil
		}

		child, exists := object[segment.Field]
		if !exists || child == nil {
			if path[1].Kind == KeySegment || path[1].Kind == ValueSegment {
				child = []any{}
			} else {
				child = map[string]any{}
			}
		}
		if err := setPath(&child, path[1:], value); err != nil {
			return err
		}
		object[segment.Field] = child
		return nil

	case KeySegment:
		list, ok := (*root).([]any)
		if !ok {
			if *root == nil {
				list = []any{}
				*root = list
			} else {
				return fmt.Errorf("ssa: cannot use key segment on %T", *root)
			}
		}

		index := findKeyElementIndex(list, segment.Key)
		if index < 0 {
			element := make(map[string]any, len(segment.Key))
			for key, keyValue := range segment.Key {
				element[key] = keyValue
			}
			list = append(list, element)
			*root = list
			index = len(list) - 1
		}

		if len(path) == 1 {
			list[index] = value
			*root = list
			return nil
		}
		return setPath(&list[index], path[1:], value)

	case ValueSegment:
		if len(path) != 1 {
			return fmt.Errorf("ssa: value segment must be the final path segment")
		}
		list, ok := (*root).([]any)
		if !ok {
			if *root == nil {
				list = []any{}
				*root = list
			} else {
				return fmt.Errorf("ssa: cannot use value segment on %T", *root)
			}
		}
		if findValueIndex(list, segment.Value) < 0 {
			list = append(list, value)
			*root = list
		}
		return nil

	default:
		return fmt.Errorf("ssa: unknown path segment kind %q", segment.Kind)
	}
}

func deletePath(root *any, path FieldPath) error {
	if len(path) == 0 {
		return fmt.Errorf("ssa: cannot delete empty path")
	}

	segment := path[0]
	switch segment.Kind {
	case FieldSegment:
		object, err := asMutableMap(root)
		if err != nil {
			return err
		}
		if len(path) == 1 {
			delete(object, segment.Field)
			return nil
		}
		child, exists := object[segment.Field]
		if !exists {
			return nil
		}
		if err := deletePath(&child, path[1:]); err != nil {
			return err
		}
		object[segment.Field] = child
		return nil

	case KeySegment:
		list, ok := (*root).([]any)
		if !ok {
			return nil
		}
		index := findKeyElementIndex(list, segment.Key)
		if index < 0 {
			return nil
		}
		if len(path) == 1 {
			*root = append(list[:index], list[index+1:]...)
			return nil
		}
		return deletePath(&list[index], path[1:])

	case ValueSegment:
		if len(path) != 1 {
			return fmt.Errorf("ssa: value segment must be the final path segment")
		}
		list, ok := (*root).([]any)
		if !ok {
			return nil
		}
		index := findValueIndex(list, segment.Value)
		if index < 0 {
			return nil
		}
		*root = append(list[:index], list[index+1:]...)
		return nil

	default:
		return fmt.Errorf("ssa: unknown path segment kind %q", segment.Kind)
	}
}

func asMutableMap(root *any) (map[string]any, error) {
	object, ok := (*root).(map[string]any)
	if ok {
		return object, nil
	}
	if *root == nil {
		object = map[string]any{}
		*root = object
		return object, nil
	}
	return nil, fmt.Errorf("ssa: expected object at path, got %T", *root)
}

func findKeyElementIndex(list []any, selector map[string]any) int {
	if len(selector) == 0 {
		return -1
	}
	for index, item := range list {
		element, ok := item.(map[string]any)
		if !ok {
			continue
		}
		matched := true
		for key, expected := range selector {
			actual, exists := element[key]
			if !exists || !ValuesEqual(actual, expected) {
				matched = false
				break
			}
		}
		if matched {
			return index
		}
	}
	return -1
}

func findValueIndex(list []any, wanted any) int {
	for index, item := range list {
		if ValuesEqual(item, wanted) {
			return index
		}
	}
	return -1
}

func setObjectPath(object map[string]any, path FieldPath, value any) error {
	var root any = object
	return setPath(&root, path, value)
}

func deleteObjectPath(object map[string]any, path FieldPath) error {
	var root any = object
	return deletePath(&root, path)
}
