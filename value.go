package strategicmerge

import (
	"encoding/json"
	"fmt"
	"reflect"
	"strconv"
)

func deepCopyValue(value any) any {
	if value == nil {
		return nil
	}
	switch typed := value.(type) {
	case map[string]any:
		out := make(map[string]any, len(typed))
		for key, item := range typed {
			out[key] = deepCopyValue(item)
		}
		return out
	case []any:
		out := make([]any, len(typed))
		for index, item := range typed {
			out[index] = deepCopyValue(item)
		}
		return out
	default:
		return value
	}
}

// genericValue converts common typed maps and slices into the JSON-like
// map[string]any / []any representation used by this package.
func genericValue(value any) any {
	if value == nil {
		return nil
	}
	switch typed := value.(type) {
	case map[string]any:
		out := make(map[string]any, len(typed))
		for key, item := range typed {
			out[key] = genericValue(item)
		}
		return out
	case []any:
		out := make([]any, len(typed))
		for index, item := range typed {
			out[index] = genericValue(item)
		}
		return out
	case map[string]string:
		out := make(map[string]any, len(typed))
		for key, item := range typed {
			out[key] = item
		}
		return out
	case []string:
		out := make([]any, len(typed))
		for index, item := range typed {
			out[index] = item
		}
		return out
	default:
		rv := reflect.ValueOf(value)
		switch rv.Kind() {
		case reflect.Map:
			if rv.Type().Key().Kind() != reflect.String {
				return value
			}
			out := make(map[string]any, rv.Len())
			iter := rv.MapRange()
			for iter.Next() {
				out[iter.Key().String()] = genericValue(iter.Value().Interface())
			}
			return out
		case reflect.Slice, reflect.Array:
			out := make([]any, rv.Len())
			for index := 0; index < rv.Len(); index++ {
				out[index] = genericValue(rv.Index(index).Interface())
			}
			return out
		default:
			return value
		}
	}
}

func numericFloat(value any) (float64, bool) {
	if number, ok := value.(json.Number); ok {
		parsed, err := strconv.ParseFloat(string(number), 64)
		return parsed, err == nil
	}
	rv := reflect.ValueOf(value)
	switch rv.Kind() {
	case reflect.Int, reflect.Int8, reflect.Int16, reflect.Int32, reflect.Int64:
		return float64(rv.Int()), true
	case reflect.Uint, reflect.Uint8, reflect.Uint16, reflect.Uint32, reflect.Uint64:
		return float64(rv.Uint()), true
	case reflect.Float32, reflect.Float64:
		return rv.Float(), true
	default:
		return 0, false
	}
}
func equalValue(left, right any) bool {
	if left == nil || right == nil {
		return left == nil && right == nil
	}
	if leftNumber, leftOK := numericFloat(left); leftOK {
		if rightNumber, rightOK := numericFloat(right); rightOK {
			return leftNumber == rightNumber
		}
	}

	left = genericValue(left)
	right = genericValue(right)

	switch leftTyped := left.(type) {
	case map[string]any:
		rightTyped, ok := right.(map[string]any)
		if !ok || len(leftTyped) != len(rightTyped) {
			return false
		}
		for key, leftItem := range leftTyped {
			rightItem, exists := rightTyped[key]
			if !exists || !equalValue(leftItem, rightItem) {
				return false
			}
		}
		return true
	case []any:
		rightTyped, ok := right.([]any)
		if !ok || len(leftTyped) != len(rightTyped) {
			return false
		}
		for index := range leftTyped {
			if !equalValue(leftTyped[index], rightTyped[index]) {
				return false
			}
		}
		return true
	default:
		return reflect.DeepEqual(left, right)
	}
}

func presenceEqual(leftPresent bool, left any, rightPresent bool, right any) bool {
	if leftPresent != rightPresent {
		return false
	}
	if !leftPresent {
		return true
	}
	return equalValue(left, right)
}

func mergeKeyString(value any) string {
	if value == nil {
		return ""
	}
	if text, ok := value.(string); ok {
		return text
	}
	if number, ok := numericFloat(value); ok {
		return strconv.FormatFloat(number, 'g', -1, 64)
	}
	return fmt.Sprint(value)
}

func asMap(value any) (map[string]any, bool) {
	if value == nil {
		return nil, false
	}
	converted := genericValue(value)
	result, ok := converted.(map[string]any)
	return result, ok
}

func asSlice(value any) ([]any, bool) {
	if value == nil {
		return nil, false
	}
	converted := genericValue(value)
	result, ok := converted.([]any)
	return result, ok
}

func joinSchemaPath(parent, key string) string {
	if parent == "" {
		return key
	}
	return parent + "." + key
}

func joinDisplayPath(parent, key string) string {
	if parent == "" {
		return key
	}
	return parent + "." + key
}

func unionKeys(maps ...map[string]any) []string {
	seen := make(map[string]struct{})
	for _, object := range maps {
		for key := range object {
			seen[key] = struct{}{}
		}
	}
	keys := make([]string, 0, len(seen))
	for key := range seen {
		keys = append(keys, key)
	}
	sortStrings(keys)
	return keys
}

func sortStrings(values []string) {
	for i := 1; i < len(values); i++ {
		for j := i; j > 0 && values[j-1] > values[j]; j-- {
			values[j-1], values[j] = values[j], values[j-1]
		}
	}
}
