package strategicmerge

import (
	"fmt"
	"sort"
	"strings"
)

// ApplyOptions configures strategic patch application.
type ApplyOptions struct {
	Schema *Schema
}

// ApplyOption configures ApplyPatch.
type ApplyOption func(*ApplyOptions)

// WithApplySchema supplies the schema used while applying a patch. The same
// schema used for CreateThreeWayMergePatch should normally be supplied here.
func WithApplySchema(schema *Schema) ApplyOption {
	return func(options *ApplyOptions) {
		if schema != nil {
			options.Schema = schema
		}
	}
}

// ApplyPatch applies a strategic merge patch to a deep copy of current and
// returns the resulting object. The input current and patch are not modified.
func ApplyPatch(current map[string]any, patch map[string]any, options ...ApplyOption) (map[string]any, error) {
	config := ApplyOptions{Schema: DefaultSchema()}
	for _, option := range options {
		if option != nil {
			option(&config)
		}
	}
	if config.Schema == nil {
		config.Schema = NewSchema()
	}
	if current == nil {
		current = map[string]any{}
	}
	result, ok := deepCopyValue(current).(map[string]any)
	if !ok {
		return nil, fmt.Errorf("strategicmerge: current root must be a JSON object")
	}
	if patch == nil {
		return result, nil
	}
	return applyMap(result, patch, "", config.Schema)
}

func isReservedDirectiveKey(key string) bool {
	return key == directivePatch ||
		strings.HasPrefix(key, directiveSetElementOrderPrefix) ||
		strings.HasPrefix(key, directiveDeleteFromPrimitivePrefix)
}

func applyMap(dst map[string]any, patch map[string]any, path string, schema *Schema) (map[string]any, error) {
	if dst == nil {
		dst = make(map[string]any)
	}

	regularKeys := make([]string, 0, len(patch))
	directiveKeys := make([]string, 0)
	for key := range patch {
		if isReservedDirectiveKey(key) {
			directiveKeys = append(directiveKeys, key)
		} else {
			regularKeys = append(regularKeys, key)
		}
	}
	sort.Strings(regularKeys)
	sort.Strings(directiveKeys)

	for _, key := range regularKeys {
		patchValue := patch[key]
		childPath := joinSchemaPath(path, key)
		if patchValue == nil {
			delete(dst, key)
			continue
		}
		fieldSchema, schemaRegistered := schema.Lookup(childPath)
		if schemaRegistered && fieldSchema.Policy == PolicyAtomic && !isPatchDirectiveObject(patchValue) {
			dst[key] = deepCopyValue(patchValue)
			continue
		}
		next, err := applyNode(dst[key], patchValue, childPath, schema)
		if err != nil {
			return nil, fmt.Errorf("field %s: %w", childPath, err)
		}
		if next == nil {
			delete(dst, key)
		} else {
			dst[key] = next
		}
	}

	for _, key := range directiveKeys {
		value := patch[key]
		switch {
		case strings.HasPrefix(key, directiveSetElementOrderPrefix):
			suffix := strings.TrimPrefix(key, directiveSetElementOrderPrefix)
			if err := applySetElementOrder(dst, suffix, value, path, schema); err != nil {
				return nil, fmt.Errorf("directive %s: %w", key, err)
			}
		case strings.HasPrefix(key, directiveDeleteFromPrimitivePrefix):
			suffix := strings.TrimPrefix(key, directiveDeleteFromPrimitivePrefix)
			if err := applyDeleteFromPrimitiveList(dst, suffix, value, path, schema); err != nil {
				return nil, fmt.Errorf("directive %s: %w", key, err)
			}
		case key == directivePatch:
			// A standalone $patch object is intercepted by applyNode. A
			// sibling $patch key inside a merge-list item is handled by
			// applyAssociativeList before applyMap is called.
		}
	}

	return dst, nil
}

func isPatchDirectiveObject(value any) bool {
	object, ok := value.(map[string]any)
	if !ok {
		return false
	}
	_, ok = object[directivePatch].(string)
	return ok
}

func applyNode(current any, patch any, path string, schema *Schema) (any, error) {
	if patch == nil {
		return nil, nil
	}
	switch patchValue := patch.(type) {
	case map[string]any:
		if operation, ok := patchValue[directivePatch].(string); ok {
			return applyDirectiveObject(current, patchValue, operation)
		}
		currentMap, _ := asMap(current)
		return applyMap(currentMap, patchValue, path, schema)
	case []any:
		return applyList(current, patchValue, path, schema)
	default:
		return deepCopyValue(patch), nil
	}
}

func applyDirectiveObject(current any, directive map[string]any, operation string) (any, error) {
	switch operation {
	case patchOperationDelete:
		return nil, nil
	case patchOperationReplace:
		if value, exists := directive["value"]; exists {
			return deepCopyValue(value), nil
		}
		if len(directive) == 1 {
			switch current.(type) {
			case map[string]any:
				return map[string]any{}, nil
			case []any:
				return []any{}, nil
			default:
				return nil, nil
			}
		}
		replacement := make(map[string]any, len(directive)-1)
		for key, value := range directive {
			if key != directivePatch {
				replacement[key] = deepCopyValue(value)
			}
		}
		return replacement, nil
	default:
		return nil, fmt.Errorf("unsupported $patch operation %q", operation)
	}
}

func applyList(current any, patch []any, path string, schema *Schema) (any, error) {
	for _, entry := range patch {
		directive, ok := entry.(map[string]any)
		if !ok {
			continue
		}
		operation, hasOperation := directive[directivePatch].(string)
		if !hasOperation {
			continue
		}
		switch operation {
		case patchOperationReplace:
			return applyReplaceDirectiveList(patch, path, schema)
		case patchOperationDelete:
			if entryHasMergeKey(directive, path, schema) {
				continue
			}
			return nil, nil
		default:
			return nil, fmt.Errorf("unsupported $patch operation %q in list at %s", operation, path)
		}
	}

	fieldSchema, hasSchema := schema.Lookup(path)
	if hasSchema && fieldSchema.Policy == PolicyMergeList && fieldSchema.MergeKey != "" {
		return applyAssociativeList(current, patch, path, fieldSchema.MergeKey, schema)
	}
	if hasSchema && fieldSchema.Policy == PolicyAtomic {
		return deepCopyValue(patch), nil
	}
	if mergeKey := inferAssociativeKey(patch, current); mergeKey != "" {
		return applyAssociativeList(current, patch, path, mergeKey, schema)
	}
	return deepCopyValue(patch), nil
}

func entryHasMergeKey(entry map[string]any, path string, schema *Schema) bool {
	if fieldSchema, ok := schema.Lookup(path); ok && fieldSchema.MergeKey != "" {
		if value, exists := entry[fieldSchema.MergeKey]; exists && value != nil {
			return true
		}
	}
	for key, value := range entry {
		if isReservedDirectiveKey(key) {
			continue
		}
		if value != nil {
			return true
		}
	}
	return false
}

func applyReplaceDirectiveList(patch []any, path string, schema *Schema) (any, error) {
	var base any = []any{}
	for _, entry := range patch {
		directive, ok := entry.(map[string]any)
		if !ok {
			continue
		}
		if operation, _ := directive[directivePatch].(string); operation != patchOperationReplace {
			continue
		}
		if value, exists := directive["value"]; exists {
			base = deepCopyValue(value)
		} else {
			base = []any{}
		}
		break
	}

	ordinary := make([]any, 0, len(patch))
	for _, entry := range patch {
		if object, ok := entry.(map[string]any); ok {
			if _, isDirective := object[directivePatch]; isDirective {
				continue
			}
		}
		ordinary = append(ordinary, entry)
	}

	fieldSchema, hasSchema := schema.Lookup(path)
	if hasSchema && fieldSchema.Policy == PolicyMergeList && fieldSchema.MergeKey != "" {
		return applyAssociativeList(base, ordinary, path, fieldSchema.MergeKey, schema)
	}
	if mergeKey := inferAssociativeKey(ordinary, base); mergeKey != "" {
		return applyAssociativeList(base, ordinary, path, mergeKey, schema)
	}
	return deepCopyValue(ordinary), nil
}

func applyAssociativeList(current any, patch []any, path, mergeKey string, schema *Schema) ([]any, error) {
	result := make([]any, 0)
	if current != nil {
		existing, ok := asSlice(current)
		if !ok {
			return nil, fmt.Errorf("current value at %s is not an array", path)
		}
		copied := deepCopyValue(existing)
		result, _ = copied.([]any)
	}

	for _, entry := range patch {
		itemPatch, ok := entry.(map[string]any)
		if !ok {
			return nil, fmt.Errorf("associative list patch entry at %s must be an object", path)
		}

		if operation, hasOperation := itemPatch[directivePatch].(string); hasOperation {
			switch operation {
			case patchOperationDelete:
				keyValue, exists := itemPatch[mergeKey]
				if !exists || keyValue == nil {
					return nil, fmt.Errorf("delete list item at %s is missing merge key %q", path, mergeKey)
				}
				result = removeAssociativeItem(result, mergeKey, keyValue)
			case patchOperationReplace:
				return nil, fmt.Errorf("$patch: replace must be a whole-list directive at %s", path)
			default:
				return nil, fmt.Errorf("unsupported $patch operation %q at %s", operation, path)
			}
			continue
		}

		keyValue, exists := itemPatch[mergeKey]
		if !exists || keyValue == nil {
			return nil, fmt.Errorf("list patch item at %s is missing merge key %q", path, mergeKey)
		}
		key := mergeKeyString(keyValue)
		index := findAssociativeIndex(result, mergeKey, key)
		if index >= 0 {
			existingItem, ok := result[index].(map[string]any)
			if !ok {
				return nil, fmt.Errorf("existing list item at %s[%d] is not an object", path, index)
			}
			merged, err := applyMap(existingItem, itemPatch, path, schema)
			if err != nil {
				return nil, err
			}
			result[index] = merged
		} else {
			merged, err := applyMap(map[string]any{}, itemPatch, path, schema)
			if err != nil {
				return nil, err
			}
			result = append(result, merged)
		}
	}
	return result, nil
}

func findAssociativeIndex(list []any, mergeKey, key string) int {
	for index, element := range list {
		item, ok := element.(map[string]any)
		if !ok {
			continue
		}
		if value, exists := item[mergeKey]; exists && mergeKeyString(value) == key {
			return index
		}
	}
	return -1
}

func removeAssociativeItem(list []any, mergeKey string, keyValue any) []any {
	key := mergeKeyString(keyValue)
	result := make([]any, 0, len(list))
	for _, element := range list {
		item, ok := element.(map[string]any)
		if ok {
			if value, exists := item[mergeKey]; exists && mergeKeyString(value) == key {
				continue
			}
		}
		result = append(result, element)
	}
	return result
}

func inferAssociativeKey(patch []any, current any) string {
	preferred := []string{"name", "id", "key", "containerPort", "mountPath"}
	for _, candidate := range preferred {
		if allObjectEntriesHaveKey(patch, candidate) {
			return candidate
		}
	}
	if currentList, ok := asSlice(current); ok && len(currentList) > 0 {
		currentKeys := commonObjectKeys(currentList)
		for _, candidate := range currentKeys {
			if allObjectEntriesHaveKey(patch, candidate) {
				return candidate
			}
		}
	}
	return ""
}

func allObjectEntriesHaveKey(entries []any, key string) bool {
	objectCount := 0
	for _, entry := range entries {
		object, ok := entry.(map[string]any)
		if !ok {
			continue
		}
		if _, isDirective := object[directivePatch]; isDirective {
			continue
		}
		objectCount++
		value, exists := object[key]
		if !exists || value == nil {
			return false
		}
	}
	return objectCount > 0
}

func commonObjectKeys(list []any) []string {
	common := map[string]int{}
	count := 0
	for _, element := range list {
		object, ok := element.(map[string]any)
		if !ok {
			continue
		}
		count++
		for key := range object {
			if !isReservedDirectiveKey(key) {
				common[key]++
			}
		}
	}
	keys := make([]string, 0, len(common))
	for key, occurrences := range common {
		if occurrences == count {
			keys = append(keys, key)
		}
	}
	sort.Strings(keys)
	return keys
}

type orderedEntry struct {
	value    any
	key      string
	original int
}

func resolveDirectiveList(dst map[string]any, suffix, parentPath string, schema *Schema) (string, string, []any, error) {
	if value, exists := dst[suffix]; exists {
		if list, ok := asSlice(value); ok {
			mergeKey := ""
			if fieldSchema, found := schema.Lookup(joinSchemaPath(parentPath, suffix)); found && fieldSchema.Policy == PolicyMergeList {
				mergeKey = fieldSchema.MergeKey
			}
			if mergeKey == "" {
				mergeKey = inferElementKey(list, suffix)
			}
			return suffix, mergeKey, list, nil
		}
	}

	if fieldSchema, found := schema.Lookup(joinSchemaPath(parentPath, suffix)); found && fieldSchema.Policy == PolicyMergeList {
		if value, exists := dst[suffix]; exists {
			if list, ok := asSlice(value); ok {
				return suffix, fieldSchema.MergeKey, list, nil
			}
		}
	}

	if field, fieldSchema, found := schema.ChildMergeList(parentPath, suffix); found {
		if value, exists := dst[field]; exists {
			if list, ok := asSlice(value); ok {
				return field, fieldSchema.MergeKey, list, nil
			}
		}
	}

	for field, value := range dst {
		list, ok := asSlice(value)
		if !ok || len(list) == 0 {
			continue
		}
		if key := inferElementKey(list, suffix); key != "" {
			return field, key, list, nil
		}
	}

	return "", "", nil, fmt.Errorf("no list found for directive suffix %q", suffix)
}

func inferElementKey(list []any, preferred string) string {
	if preferred != "" && listElementsHaveKey(list, preferred) {
		return preferred
	}
	keys := commonObjectKeys(list)
	for _, key := range keys {
		if key == "name" || key == "id" || key == "key" || key == "containerPort" || key == "mountPath" {
			return key
		}
	}
	if len(keys) > 0 {
		return keys[0]
	}
	return ""
}

func listElementsHaveKey(list []any, key string) bool {
	count := 0
	for _, element := range list {
		object, ok := element.(map[string]any)
		if !ok {
			continue
		}
		count++
		if value, exists := object[key]; !exists || value == nil {
			return false
		}
	}
	return count > 0
}

func applySetElementOrder(dst map[string]any, suffix string, orderValue any, parentPath string, schema *Schema) error {
	field, mergeKey, list, err := resolveDirectiveList(dst, suffix, parentPath, schema)
	if err != nil {
		return err
	}
	requested, ok := asSlice(orderValue)
	if !ok {
		return fmt.Errorf("$setElementOrder/%s value must be an array", suffix)
	}

	entries := make([]orderedEntry, 0, len(list))
	for index, element := range list {
		key := ""
		if mergeKey != "" {
			if object, ok := element.(map[string]any); ok {
				if value, exists := object[mergeKey]; exists && value != nil {
					key = mergeKeyString(value)
				}
			}
		}
		entries = append(entries, orderedEntry{value: element, key: key, original: index})
	}

	ordered := make([]any, 0, len(list))
	used := make([]bool, len(list))
	for _, wantedValue := range requested {
		wantedKey := mergeKeyString(wantedValue)
		if object, ok := wantedValue.(map[string]any); ok && mergeKey != "" {
			if value, exists := object[mergeKey]; exists {
				wantedKey = mergeKeyString(value)
			}
		}
		for index, entry := range entries {
			if used[index] || entry.key == "" || entry.key != wantedKey {
				continue
			}
			ordered = append(ordered, list[index])
			used[index] = true
			break
		}
	}
	for index := range list {
		if !used[index] {
			ordered = append(ordered, list[index])
		}
	}
	dst[field] = ordered
	return nil
}

func applyDeleteFromPrimitiveList(dst map[string]any, suffix string, removalValue any, parentPath string, schema *Schema) error {
	field, _, list, err := resolveDirectiveList(dst, suffix, parentPath, schema)
	if err != nil {
		return err
	}
	removals, ok := asSlice(removalValue)
	if !ok {
		return fmt.Errorf("$deleteFromPrimitiveList/%s value must be an array", suffix)
	}
	remaining := make([]any, 0, len(list))
	for _, element := range list {
		if containsEqualValue(removals, element) {
			continue
		}
		remaining = append(remaining, element)
	}
	dst[field] = remaining
	return nil
}

func containsEqualValue(values []any, wanted any) bool {
	for _, value := range values {
		if equalValue(value, wanted) {
			return true
		}
	}
	return false
}
