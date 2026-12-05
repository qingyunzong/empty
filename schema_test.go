package strategicmerge_test

import (
	"testing"

	strategicmerge "prescreen.local/ps-32a4c6474a"
)

func TestDefaultSchemaContainsWorkloadMergeKeys(t *testing.T) {
	schema := strategicmerge.DefaultSchema()

	containerEnv, ok := schema.Lookup("spec.template.spec.containers.env")
	requireOK(t, ok, "container env schema must be registered")
	requireEqual(t, containerEnv.Policy, strategicmerge.PolicyMergeList)
	requireEqual(t, containerEnv.MergeKey, "name")

	ports, ok := schema.Lookup("spec.template.spec.containers.ports")
	requireOK(t, ok, "container ports schema must be registered")
	requireEqual(t, ports.MergeKey, "containerPort")

	containers, ok := schema.Lookup("spec.template.spec.containers")
	requireOK(t, ok, "containers schema must be registered")
	requireEqual(t, containers.MergeKey, "name")
}

func TestCustomSchemaRegistryDrivesAssociativeAndAtomicMerge(t *testing.T) {
	schema := strategicmerge.NewSchema().
		RegisterMergeList("services", "id").
		RegisterAtomic("settings")

	original := map[string]any{
		"services": []any{
			map[string]any{"id": "a", "port": 80},
			map[string]any{"id": "b", "port": 81},
		},
		"settings":  map[string]any{"mode": "old", "nested": map[string]any{"x": 1}},
		"untracked": "old",
	}
	modified := map[string]any{
		"services": []any{
			map[string]any{"id": "a", "port": 8080},
			map[string]any{"id": "b", "port": 81},
		},
		"settings":  map[string]any{"mode": "new"},
		"untracked": "old",
	}
	current := map[string]any{
		"services": []any{
			map[string]any{"id": "a", "port": 80},
			map[string]any{"id": "b", "port": 81},
			map[string]any{"id": "c", "port": 82},
		},
		"settings":       map[string]any{"mode": "old", "nested": map[string]any{"x": 1}},
		"untracked":      "old",
		"controllerOnly": "keep",
	}

	patch := mustCreatePatch(t, original, modified, current, strategicmerge.WithSchema(schema))
	servicePatches, ok := patch["services"].([]any)
	if !ok {
		t.Fatalf("expected services list patch, got %#v", patch["services"])
	}
	serviceA := findPatchService(t, servicePatches, "a")
	requireEqual(t, serviceA["port"], 8080)
	if _, exists := serviceA["id"]; !exists {
		t.Fatal("associative patch entry must retain merge key")
	}
	requireEqual(t, patch["settings"], map[string]any{"mode": "new"})
	if _, exists := patch["controllerOnly"]; exists {
		t.Fatal("current-only top-level field must not be patched")
	}

	applied := mustApplyPatch(t, current, patch, strategicmerge.WithApplySchema(schema))
	requireEqual(t, applied["settings"], map[string]any{"mode": "new"})
	requireEqual(t, applied["controllerOnly"], "keep")
	services := applied["services"].([]any)
	requireEqual(t, serviceIDs(services), []string{"a", "b", "c"})
	requireEqual(t, servicePort(t, services, "a"), 8080)
	requireEqual(t, servicePort(t, services, "c"), 82)
}

func TestSchemaRegistrationRequiresMergeKey(t *testing.T) {
	defer func() {
		if recovered := recover(); recovered == nil {
			t.Fatal("RegisterMergeList without key must panic")
		}
	}()
	strategicmerge.NewSchema().Register("bad.list", strategicmerge.FieldSchema{
		Policy: strategicmerge.PolicyMergeList,
	})
}

func findPatchService(t *testing.T, entries []any, id string) map[string]any {
	t.Helper()
	for _, entry := range entries {
		item := entry.(map[string]any)
		if item["id"] == id {
			return item
		}
	}
	t.Fatalf("service patch %q not found: %#v", id, entries)
	return nil
}

func serviceIDs(services []any) []string {
	ids := make([]string, 0, len(services))
	for _, entry := range services {
		ids = append(ids, entry.(map[string]any)["id"].(string))
	}
	return ids
}

func servicePort(t *testing.T, services []any, id string) int {
	t.Helper()
	for _, entry := range services {
		item := entry.(map[string]any)
		if item["id"] == id {
			return item["port"].(int)
		}
	}
	t.Fatalf("service %q not found", id)
	return 0
}
