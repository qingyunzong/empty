package strategicmerge

import (
	"fmt"
	"sort"
)

// ConflictPolicy controls how CreateThreeWayMergePatch handles concurrent
// changes to the same three-way path.
type ConflictPolicy int

const (
	// ConflictPolicyError reports all conflicts as *ConflictError. The returned
	// patch is nil. This is the safe default for a release control plane.
	ConflictPolicyError ConflictPolicy = iota
	// ConflictPolicyOverwrite resolves conflicts in favor of modified.
	ConflictPolicyOverwrite
	// ConflictPolicyKeepCurrent resolves conflicts in favor of current.
	ConflictPolicyKeepCurrent
)

// DeleteStyle controls how ordinary field deletions are encoded.
type DeleteStyle int

const (
	// DeleteStyleNull emits a JSON null, which JSON merge and this package's
	// applier both interpret as deletion.
	DeleteStyleNull DeleteStyle = iota
	// DeleteStyleDirective emits {"$patch":"delete"} for whole-field deletion.
	DeleteStyleDirective
)

// Options configures three-way patch computation.
type Options struct {
	Schema         *Schema
	ConflictPolicy ConflictPolicy
	DeleteStyle    DeleteStyle
}

// Option configures Options.
type Option func(*Options)

// WithSchema supplies the Schema registry used for merge strategies.
func WithSchema(schema *Schema) Option {
	return func(options *Options) {
		if schema != nil {
			options.Schema = schema
		}
	}
}

// WithConflictPolicy selects strict reporting, modified-wins, or current-wins.
func WithConflictPolicy(policy ConflictPolicy) Option {
	return func(options *Options) { options.ConflictPolicy = policy }
}

// WithDeleteStyle selects null or $patch: delete for whole-field removals.
func WithDeleteStyle(style DeleteStyle) Option {
	return func(options *Options) { options.DeleteStyle = style }
}

func resolveOptions(options []Option) Options {
	config := Options{
		Schema:         DefaultSchema(),
		ConflictPolicy: ConflictPolicyError,
		DeleteStyle:    DeleteStyleNull,
	}
	for _, option := range options {
		if option != nil {
			option(&config)
		}
	}
	if config.Schema == nil {
		config.Schema = NewSchema()
	}
	return config
}

// ThreeWayResult is the detailed result of ComputeThreeWayMerge.
type ThreeWayResult struct {
	Patch     map[string]any
	Conflicts []Conflict
}

// CreateThreeWayMergePatch computes a schema-aware strategic merge patch.
//
// original is the last snapshot delivered by the control plane, modified is
// the new target snapshot, and current is the live object. Fields absent from
// original and modified but present in current are controller-injected and
// are never removed. Fields present in original but absent from modified are
// explicit user deletions and are encoded for removal from current.
func CreateThreeWayMergePatch(original, modified, current map[string]any, options ...Option) (map[string]any, error) {
	config := resolveOptions(options)
	result, err := computeThreeWay(config, original, modified, current)
	if err != nil {
		return nil, err
	}
	if len(result.Conflicts) > 0 && config.ConflictPolicy == ConflictPolicyError {
		return nil, &ConflictError{Conflicts: result.Conflicts}
	}
	return result.Patch, nil
}

// ComputeThreeWayMerge always returns the computed patch and collected
// conflicts. Unlike CreateThreeWayMergePatch, it does not convert conflicts
// into an error and is useful for control-plane reporting.
func ComputeThreeWayMerge(original, modified, current map[string]any, options ...Option) (*ThreeWayResult, error) {
	config := resolveOptions(options)
	return computeThreeWay(config, original, modified, current)
}

func computeThreeWay(config Options, original, modified, current map[string]any) (*ThreeWayResult, error) {
	if original == nil {
		original = map[string]any{}
	}
	if modified == nil {
		modified = map[string]any{}
	}
	if current == nil {
		current = map[string]any{}
	}
	builder := &threeWayBuilder{config: config}
	patch := make(map[string]any)
	if err := builder.diffMap("", "", original, modified, current, patch); err != nil {
		return nil, err
	}
	sort.SliceStable(builder.conflicts, func(i, j int) bool {
		if builder.conflicts[i].Path != builder.conflicts[j].Path {
			return builder.conflicts[i].Path < builder.conflicts[j].Path
		}
		return builder.conflicts[i].Kind < builder.conflicts[j].Kind
	})
	return &ThreeWayResult{Patch: patch, Conflicts: builder.conflicts}, nil
}

type threeWayBuilder struct {
	config    Options
	conflicts []Conflict
}

func (b *threeWayBuilder) addConflict(conflict Conflict) {
	b.conflicts = append(b.conflicts, conflict)
}

func (b *threeWayBuilder) diffMap(schemaPath, displayPath string, original, modified, current map[string]any, patch map[string]any) error {
	for _, key := range unionKeys(original, modified, current) {
		originalValue, originalPresent := original[key]
		modifiedValue, modifiedPresent := modified[key]
		currentValue, currentPresent := current[key]

		childSchemaPath := joinSchemaPath(schemaPath, key)
		childDisplayPath := joinDisplayPath(displayPath, key)
		fieldSchema, registered := b.config.Schema.Lookup(childSchemaPath)

		if registered && fieldSchema.Policy == PolicyMergeList {
			if !modifiedPresent || modifiedValue == nil {
				b.diffAtomic(childDisplayPath, key, originalValue, modifiedValue, currentValue, originalPresent, modifiedPresent, currentPresent, patch)
			} else if err := b.diffMergeList(childSchemaPath, key, childDisplayPath, fieldSchema.MergeKey, originalValue, modifiedValue, currentValue, patch); err != nil {
				return err
			}
			continue
		}

		if registered && fieldSchema.Policy == PolicyAtomic {
			b.diffAtomic(childDisplayPath, key, originalValue, modifiedValue, currentValue, originalPresent, modifiedPresent, currentPresent, patch)
			continue
		}

		if !modifiedPresent || modifiedValue == nil {
			b.diffAtomic(childDisplayPath, key, originalValue, modifiedValue, currentValue, originalPresent, modifiedPresent, currentPresent, patch)
			continue
		}

		originalMap, originalIsMap := asMap(originalValue)
		modifiedMap, modifiedIsMap := asMap(modifiedValue)
		currentMap, currentIsMap := asMap(currentValue)
		if originalIsMap || modifiedIsMap || currentIsMap {
			if (originalPresent && !originalIsMap) || (modifiedPresent && !modifiedIsMap) || (currentPresent && !currentIsMap) {
				b.diffAtomic(childDisplayPath, key, originalValue, modifiedValue, currentValue, originalPresent, modifiedPresent, currentPresent, patch)
				continue
			}
			childPatch := make(map[string]any)
			if err := b.diffMap(childSchemaPath, childDisplayPath, originalMap, modifiedMap, currentMap, childPatch); err != nil {
				return err
			}
			if len(childPatch) > 0 {
				patch[key] = childPatch
			}
			continue
		}

		b.diffAtomic(childDisplayPath, key, originalValue, modifiedValue, currentValue, originalPresent, modifiedPresent, currentPresent, patch)
	}
	return nil
}

func (b *threeWayBuilder) diffAtomic(displayPath, key string, original, modified, current any, originalPresent, modifiedPresent, currentPresent bool, patch map[string]any) {
	userChanged := !presenceEqual(originalPresent, original, modifiedPresent, modified)
	if !userChanged {
		return
	}
	externalChanged := !presenceEqual(originalPresent, original, currentPresent, current)
	if !externalChanged {
		b.emitUserValue(patch, key, modified, modifiedPresent)
		return
	}
	if presenceEqual(modifiedPresent, modified, currentPresent, current) {
		return
	}

	b.addConflict(Conflict{
		Path:     displayPath,
		Kind:     ConflictConcurrentScalar,
		Original: deepCopyValue(original),
		Modified: deepCopyValue(modified),
		Current:  deepCopyValue(current),
		Message:  "modified and current both changed the field relative to original",
	})
	if b.config.ConflictPolicy == ConflictPolicyKeepCurrent {
		return
	}
	b.emitUserValue(patch, key, modified, modifiedPresent)
}

func (b *threeWayBuilder) emitUserValue(patch map[string]any, key string, modified any, modifiedPresent bool) {
	if !modifiedPresent || modified == nil {
		if b.config.DeleteStyle == DeleteStyleDirective {
			patch[key] = map[string]any{directivePatch: patchOperationDelete}
			return
		}
		patch[key] = nil
		return
	}
	patch[key] = deepCopyValue(modified)
}

type mergeListEntry struct {
	item     map[string]any
	key      string
	keyValue any
}

type mergeListIndex struct {
	entries []*mergeListEntry
	byKey   map[string]*mergeListEntry
}

func indexMergeList(value any, mergeKey string) (*mergeListIndex, error) {
	index := &mergeListIndex{byKey: make(map[string]*mergeListEntry)}
	if value == nil {
		return index, nil
	}
	items, ok := asSlice(value)
	if !ok {
		return nil, fmt.Errorf("strategicmerge: merge list for key %q must be an array", mergeKey)
	}
	for _, element := range items {
		item, ok := asMap(element)
		if !ok {
			return nil, fmt.Errorf("strategicmerge: merge-list element for key %q must be an object", mergeKey)
		}
		keyValue, exists := item[mergeKey]
		if !exists || keyValue == nil {
			return nil, fmt.Errorf("strategicmerge: merge-list item is missing patchMergeKey %q", mergeKey)
		}
		key := mergeKeyString(keyValue)
		if _, duplicate := index.byKey[key]; duplicate {
			return nil, fmt.Errorf("strategicmerge: duplicate merge key %q for %q", key, mergeKey)
		}
		entry := &mergeListEntry{item: item, key: key, keyValue: deepCopyValue(keyValue)}
		index.byKey[key] = entry
		index.entries = append(index.entries, entry)
	}
	return index, nil
}

func (index *mergeListIndex) keys() []string {
	keys := make([]string, 0, len(index.entries))
	for _, entry := range index.entries {
		keys = append(keys, entry.key)
	}
	return keys
}

func (index *mergeListIndex) keyValues() []any {
	values := make([]any, 0, len(index.entries))
	for _, entry := range index.entries {
		values = append(values, deepCopyValue(entry.keyValue))
	}
	return values
}

func equalStringSequences(left, right []string) bool {
	if len(left) != len(right) {
		return false
	}
	for index := range left {
		if left[index] != right[index] {
			return false
		}
	}
	return true
}

func relativeSequenceEqual(left, right []string, allowed map[string]bool) bool {
	filteredLeft := make([]string, 0, len(left))
	filteredRight := make([]string, 0, len(right))
	for _, key := range left {
		if allowed[key] {
			filteredLeft = append(filteredLeft, key)
		}
	}
	for _, key := range right {
		if allowed[key] {
			filteredRight = append(filteredRight, key)
		}
	}
	return equalStringSequences(filteredLeft, filteredRight)
}

func deleteMergeListItemMarker(mergeKey string, keyValue any) map[string]any {
	return map[string]any{
		mergeKey:       deepCopyValue(keyValue),
		directivePatch: patchOperationDelete,
	}
}

func (b *threeWayBuilder) diffMergeList(schemaPath, field, displayPath, mergeKey string, original, modified, current any, parentPatch map[string]any) error {
	originalIndex, err := indexMergeList(original, mergeKey)
	if err != nil {
		return err
	}
	modifiedIndex, err := indexMergeList(modified, mergeKey)
	if err != nil {
		return err
	}
	currentIndex, err := indexMergeList(current, mergeKey)
	if err != nil {
		return err
	}

	listPatch := make([]any, 0)
	seenKeys := make(map[string]bool)
	unionOrder := make([]string, 0)
	addUnion := func(index *mergeListIndex) {
		for _, entry := range index.entries {
			if !seenKeys[entry.key] {
				seenKeys[entry.key] = true
				unionOrder = append(unionOrder, entry.key)
			}
		}
	}
	addUnion(modifiedIndex)
	addUnion(originalIndex)
	addUnion(currentIndex)

	for _, key := range unionOrder {
		originalEntry := originalIndex.byKey[key]
		modifiedEntry := modifiedIndex.byKey[key]
		currentEntry := currentIndex.byKey[key]
		itemDisplayPath := fmt.Sprintf("%s[%s=%s]", displayPath, mergeKey, key)

		switch {
		case originalEntry != nil && modifiedEntry != nil && currentEntry != nil:
			itemPatch := make(map[string]any)
			if err := b.diffMap(schemaPath, itemDisplayPath, originalEntry.item, modifiedEntry.item, currentEntry.item, itemPatch); err != nil {
				return err
			}
			if len(itemPatch) > 0 {
				itemPatch[mergeKey] = deepCopyValue(modifiedEntry.keyValue)
				listPatch = append(listPatch, itemPatch)
			}

		case originalEntry != nil && modifiedEntry == nil && currentEntry != nil:
			if equalValue(originalEntry.item, currentEntry.item) {
				listPatch = append(listPatch, deleteMergeListItemMarker(mergeKey, originalEntry.keyValue))
				continue
			}
			b.addConflict(Conflict{
				Path:     itemDisplayPath,
				Kind:     ConflictDeleteModify,
				Original: deepCopyValue(originalEntry.item),
				Modified: nil,
				Current:  deepCopyValue(currentEntry.item),
				Message:  "modified deleted the list item while current changed it",
			})
			if b.config.ConflictPolicy != ConflictPolicyKeepCurrent {
				listPatch = append(listPatch, deleteMergeListItemMarker(mergeKey, originalEntry.keyValue))
			}

		case originalEntry != nil && modifiedEntry == nil && currentEntry == nil:
			// Both sides removed the item; the live state already matches.

		case originalEntry == nil && modifiedEntry != nil && currentEntry != nil:
			itemPatch := make(map[string]any)
			if err := b.diffMap(schemaPath, itemDisplayPath, map[string]any{}, modifiedEntry.item, currentEntry.item, itemPatch); err != nil {
				return err
			}
			if len(itemPatch) > 0 {
				itemPatch[mergeKey] = deepCopyValue(modifiedEntry.keyValue)
				listPatch = append(listPatch, itemPatch)
			}

		case originalEntry == nil && modifiedEntry != nil && currentEntry == nil:
			itemPatch := make(map[string]any)
			if err := b.diffMap(schemaPath, itemDisplayPath, map[string]any{}, modifiedEntry.item, map[string]any{}, itemPatch); err != nil {
				return err
			}
			if len(itemPatch) > 0 {
				itemPatch[mergeKey] = deepCopyValue(modifiedEntry.keyValue)
				listPatch = append(listPatch, itemPatch)
			}

		case originalEntry != nil && modifiedEntry != nil && currentEntry == nil:
			if equalValue(originalEntry.item, modifiedEntry.item) {
				// The user did not change this item; accept the external deletion.
				continue
			}
			b.addConflict(Conflict{
				Path:     itemDisplayPath,
				Kind:     ConflictModifyDelete,
				Original: deepCopyValue(originalEntry.item),
				Modified: deepCopyValue(modifiedEntry.item),
				Current:  nil,
				Message:  "modified changed the list item while current deleted it",
			})
			if b.config.ConflictPolicy != ConflictPolicyKeepCurrent {
				listPatch = append(listPatch, deepCopyValue(modifiedEntry.item))
			}

		case originalEntry == nil && modifiedEntry == nil && currentEntry != nil:
			// Controller-created item: never include it in the patch.
		}
	}

	if len(listPatch) > 0 {
		parentPatch[field] = listPatch
	}

	originalOrder := originalIndex.keys()
	modifiedOrder := modifiedIndex.keys()
	currentOrder := currentIndex.keys()
	if !equalStringSequences(originalOrder, modifiedOrder) {
		order := make([]any, 0, len(modifiedIndex.entries)+len(currentIndex.entries))
		for _, entry := range modifiedIndex.entries {
			order = append(order, deepCopyValue(entry.keyValue))
		}
		for _, entry := range currentIndex.entries {
			if _, inModified := modifiedIndex.byKey[entry.key]; inModified {
				continue
			}
			if _, inOriginal := originalIndex.byKey[entry.key]; inOriginal {
				// It is an original item removed by modified and represented by
				// a delete marker above.
				continue
			}
			order = append(order, deepCopyValue(entry.keyValue))
		}

		emitOrder := true
		if equalStringSequences(modifiedOrder, currentOrder) {
			emitOrder = false
		} else {
			retainedByModified := make(map[string]bool, len(modifiedIndex.byKey))
			for key := range modifiedIndex.byKey {
				if _, inOriginal := originalIndex.byKey[key]; inOriginal {
					retainedByModified[key] = true
				}
			}
			if !relativeSequenceEqual(originalOrder, currentOrder, retainedByModified) {
				b.addConflict(Conflict{
					Path:     displayPath + ":order",
					Kind:     ConflictOrder,
					Original: originalIndex.keyValues(),
					Modified: modifiedIndex.keyValues(),
					Current:  currentIndex.keyValues(),
					Message:  "modified and current reordered retained list elements differently",
				})
				if b.config.ConflictPolicy == ConflictPolicyKeepCurrent {
					emitOrder = false
				}
			}
		}

		if emitOrder {
			parentPatch[setElementOrderDirective(field)] = order
		}
	}

	return nil
}
