package ssa

import (
	"sort"
	"time"
)

// ManagedField is the engine's in-memory representation of one entry in
// metadata.managedFields.
type ManagedField struct {
	Manager    string
	Operation  string
	APIVersion string
	Time       *time.Time
	Fields     *FieldSet
}

// Clone returns a deep copy of the managed-field record.
func (m ManagedField) Clone() ManagedField {
	clone := m
	if m.Time != nil {
		timeCopy := *m.Time
		clone.Time = &timeCopy
	}
	clone.Fields = m.Fields.Clone()
	return clone
}

// FieldsV1FromSet renders a flat structured FieldSet as the nested
// fieldsV1 object used by Kubernetes metadata.
func FieldsV1FromSet(set *FieldSet) map[string]any {
	root := map[string]any{}
	if set == nil {
		return root
	}
	for _, path := range set.Paths() {
		current := root
		for index, segment := range path {
			key := segment.String()
			if index == len(path)-1 {
				if _, exists := current[key]; !exists {
					current[key] = map[string]any{}
				}
				continue
			}
			next, ok := current[key].(map[string]any)
			if !ok || next == nil {
				next = map[string]any{}
				current[key] = next
			}
			current = next
		}
	}

	for _, path := range set.Paths() {
		if !setHasDescendant(path, set) {
			continue
		}
		node := root
		for _, segment := range path {
			next, ok := node[segment.String()].(map[string]any)
			if !ok {
				break
			}
			node = next
		}
		node["."] = map[string]any{}
	}
	return root
}

func setHasDescendant(path FieldPath, set *FieldSet) bool {
	for _, candidate := range set.Paths() {
		if candidate.Depth() <= path.Depth() {
			continue
		}
		if candidate[:path.Depth()].Equal(path) {
			return true
		}
	}
	return false
}

// FieldSetFromFieldsV1 converts a Kubernetes nested fieldsV1 tree into a flat
// structured FieldSet.
func FieldSetFromFieldsV1(fieldsV1 map[string]any) *FieldSet {
	set := NewFieldSet()
	walkFieldsV1(nil, fieldsV1, set)
	return set
}

func walkFieldsV1(prefix FieldPath, node map[string]any, set *FieldSet) {
	keys := make([]string, 0, len(node))
	for key := range node {
		keys = append(keys, key)
	}
	sort.Strings(keys)

	for _, key := range keys {
		if key == "." {
			if len(prefix) > 0 {
				set.Add(prefix.Clone())
			}
			continue
		}
		parsed, err := ParsePath(key)
		if err != nil || len(parsed) == 0 {
			parsed = NewPath(Field(key))
		}
		path := append(prefix.Clone(), parsed...)
		set.Add(path)

		child, ok := node[key].(map[string]any)
		if ok && len(child) > 0 {
			walkFieldsV1(path, child, set)
		}
	}
}

// FieldSetFromManagedEntry reads fieldsV1 and also accepts simplified flat
// fields/paths representations used by embedded control planes and tests.
func FieldSetFromManagedEntry(entry map[string]any) (*FieldSet, error) {
	if rawFieldsV1, ok := entry["fieldsV1"].(map[string]any); ok {
		return FieldSetFromFieldsV1(rawFieldsV1), nil
	}

	set := NewFieldSet()
	for _, key := range []string{"fields", "fieldSet", "paths", "ownedFields"} {
		rawPaths, ok := entry[key].([]any)
		if !ok {
			continue
		}
		for _, rawPath := range rawPaths {
			text, ok := rawPath.(string)
			if !ok {
				continue
			}
			if err := set.AddString(text); err != nil {
				return nil, err
			}
		}
	}
	return set, nil
}

func managedFieldFromEntry(entry map[string]any) (*ManagedField, error) {
	manager, _ := entry["manager"].(string)
	if manager == "" {
		return nil, nil
	}
	fields, err := FieldSetFromManagedEntry(entry)
	if err != nil {
		return nil, err
	}
	record := &ManagedField{Manager: manager, Fields: fields}
	if operation, ok := entry["operation"].(string); ok {
		record.Operation = operation
	}
	if apiVersion, ok := entry["apiVersion"].(string); ok {
		record.APIVersion = apiVersion
	}
	if timeText, ok := entry["time"].(string); ok && timeText != "" {
		if parsedTime, err := time.Parse(time.RFC3339Nano, timeText); err == nil {
			record.Time = &parsedTime
		}
	}
	return record, nil
}

func renderManagedFields(object map[string]any, managers map[string]*ManagedField, order []string) {
	metadata, ok := object["metadata"].(map[string]any)
	if !ok || metadata == nil {
		metadata = map[string]any{}
		object["metadata"] = metadata
	}

	entries := make([]any, 0, len(order))
	for _, managerName := range order {
		record := managers[managerName]
		if record == nil {
			continue
		}
		entry := map[string]any{
			"manager":   record.Manager,
			"operation": record.Operation,
			"fieldsV1":  FieldsV1FromSet(record.Fields),
		}
		if record.APIVersion != "" {
			entry["apiVersion"] = record.APIVersion
		}
		if record.Time != nil {
			entry["time"] = record.Time.Format(time.RFC3339Nano)
		}
		entries = append(entries, entry)
	}
	metadata["managedFields"] = entries
}
