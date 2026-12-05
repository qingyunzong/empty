package strategicmerge

import (
	"sort"
	"strings"
)

// Policy describes how a schema-aware field or list participates in a merge.
type Policy string

const (
	// PolicyMap recursively merges string-keyed objects.
	PolicyMap Policy = "map"
	// PolicyAtomic replaces the complete field value when the user changes it.
	PolicyAtomic Policy = "atomic"
	// PolicyMergeList merges array elements by a patchMergeKey.
	PolicyMergeList Policy = "merge-list"
	// PolicyPrimitiveList identifies a scalar array that supports directed removal.
	PolicyPrimitiveList Policy = "primitive-list"
)

// FieldSchema is the Schema metadata for one dotted JSON field path.
type FieldSchema struct {
	Policy   Policy
	MergeKey string
}

// Schema is a registry of field merge strategies. It is safe for concurrent
// read use after construction; Register mutates the registry and is intended
// for startup configuration.
type Schema struct {
	paths map[string]FieldSchema
}

// NewSchema creates an empty schema registry.
func NewSchema() *Schema {
	return &Schema{paths: make(map[string]FieldSchema)}
}

func normalizeSchemaPath(path string) string {
	return strings.Trim(strings.TrimSpace(path), ".")
}

// Register stores strategy metadata for a dotted path such as
// spec.template.spec.containers.env.
func (s *Schema) Register(path string, field FieldSchema) *Schema {
	if s.paths == nil {
		s.paths = make(map[string]FieldSchema)
	}
	path = normalizeSchemaPath(path)
	if field.Policy == "" {
		field.Policy = PolicyMap
	}
	if field.Policy == PolicyMergeList && strings.TrimSpace(field.MergeKey) == "" {
		panic("strategicmerge: merge-list schema requires a non-empty PatchMergeKey")
	}
	s.paths[path] = field
	return s
}

// RegisterMap registers a recursively merged object field.
func (s *Schema) RegisterMap(path string) *Schema {
	return s.Register(path, FieldSchema{Policy: PolicyMap})
}

// RegisterAtomic registers a field whose complete value is atomically replaced.
func (s *Schema) RegisterAtomic(path string) *Schema {
	return s.Register(path, FieldSchema{Policy: PolicyAtomic})
}

// RegisterMergeList registers an associative list and its PatchMergeKey.
func (s *Schema) RegisterMergeList(path, mergeKey string) *Schema {
	return s.Register(path, FieldSchema{Policy: PolicyMergeList, MergeKey: mergeKey})
}

// RegisterPrimitiveList registers a scalar list.
func (s *Schema) RegisterPrimitiveList(path string) *Schema {
	return s.Register(path, FieldSchema{Policy: PolicyPrimitiveList})
}

// Lookup returns metadata for an exact dotted path.
func (s *Schema) Lookup(path string) (FieldSchema, bool) {
	if s == nil || s.paths == nil {
		return FieldSchema{}, false
	}
	field, ok := s.paths[normalizeSchemaPath(path)]
	return field, ok
}

// ChildMergeList finds a direct child associative list whose MergeKey matches
// suffix. It supports $setElementOrder/<patchMergeKey> as well as the usual
// $setElementOrder/<fieldName> form handled by exact path lookup.
func (s *Schema) ChildMergeList(parentPath, mergeKey string) (string, FieldSchema, bool) {
	if s == nil || s.paths == nil {
		return "", FieldSchema{}, false
	}
	parent := normalizeSchemaPath(parentPath)
	var matches []string
	for path, field := range s.paths {
		if field.Policy != PolicyMergeList || field.MergeKey != mergeKey {
			continue
		}
		if parent != "" && !strings.HasPrefix(path, parent+".") {
			continue
		}
		child := strings.TrimPrefix(path, parent+".")
		if strings.Contains(child, ".") {
			continue
		}
		matches = append(matches, path)
	}
	sort.Strings(matches)
	if len(matches) == 0 {
		return "", FieldSchema{}, false
	}
	path := matches[0]
	field := s.paths[path]
	return strings.TrimPrefix(path, parent+"."), field, true
}

// DefaultSchema returns a fresh registry containing common Kubernetes
// workload paths. Callers may add application-specific paths to the returned
// schema without affecting other callers.
func DefaultSchema() *Schema {
	schema := NewSchema()

	schema.RegisterAtomic("apiVersion")
	schema.RegisterAtomic("kind")
	schema.RegisterAtomic("metadata.name")
	schema.RegisterAtomic("metadata.namespace")
	schema.RegisterMap("metadata.labels")
	schema.RegisterMap("metadata.annotations")
	schema.RegisterMap("metadata.finalizers")

	schema.RegisterAtomic("spec.replicas")
	schema.RegisterAtomic("spec.paused")
	schema.RegisterMap("spec.selector.matchLabels")
	schema.RegisterMap("spec.template.metadata.labels")
	schema.RegisterMap("spec.template.metadata.annotations")

	podSpec := "spec.template.spec"
	containers := podSpec + ".containers"
	initContainers := podSpec + ".initContainers"
	schema.RegisterMergeList(containers, "name")
	schema.RegisterMergeList(initContainers, "name")
	schema.RegisterMergeList(podSpec+".volumes", "name")
	schema.RegisterMergeList(podSpec+".imagePullSecrets", "name")
	schema.RegisterMergeList(podSpec+".tolerations", "key")

	for _, containerList := range []string{containers, initContainers} {
		schema.RegisterMergeList(containerList+".env", "name")
		schema.RegisterMergeList(containerList+".ports", "containerPort")
		schema.RegisterMergeList(containerList+".volumeMounts", "mountPath")
		schema.RegisterMergeList(containerList+".envFrom", "prefix")
		schema.RegisterPrimitiveList(containerList + ".command")
		schema.RegisterPrimitiveList(containerList + ".args")
	}

	return schema
}
