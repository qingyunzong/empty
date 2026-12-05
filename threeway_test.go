package strategicmerge_test

import (
	"encoding/json"
	"testing"

	strategicmerge "prescreen.local/ps-32a4c6474a"
)

func TestHPAConcurrentReplicasArePreserved(t *testing.T) {
	schema := strategicmerge.DefaultSchema()
	baseEnv := []envVar{{Name: "LOG_LEVEL", Value: "info"}, {Name: "DEBUG", Value: "true"}}
	baseContainers := []containerSpec{{Name: "web", Image: "nginx:1.24", Env: baseEnv}}

	original := deployment(3, baseContainers)
	modified := deployment(3, []containerSpec{{Name: "web", Image: "nginx:1.26", Env: baseEnv}})
	current := deployment(3, baseContainers)
	rootSpec(t, current)["replicas"] = 5
	findContainer(t, current, "web")["resources"] = map[string]any{
		"limits": map[string]any{"cpu": "500m"},
	}

	patch := mustCreatePatch(t, original, modified, current, strategicmerge.WithSchema(schema))
	specPatch := rootSpec(t, patch)
	if _, exists := specPatch["replicas"]; exists {
		t.Fatalf("patch must not touch HPA-managed replicas: %#v", specPatch)
	}
	webPatch := patchContainer(t, patch, "web")
	requireEqual(t, webPatch["image"], "nginx:1.26")
	if _, exists := webPatch["resources"]; exists {
		t.Fatalf("patch must not remove controller-injected resources: %#v", webPatch)
	}

	applied := mustApplyPatch(t, current, patch, strategicmerge.WithApplySchema(schema))
	requireEqual(t, rootSpec(t, applied)["replicas"], 5)
	requireEqual(t, findContainer(t, applied, "web")["image"], "nginx:1.26")
	requireEqual(t, findContainer(t, applied, "web")["resources"], map[string]any{
		"limits": map[string]any{"cpu": "500m"},
	})
}

func TestMergeContainersByNameAndDeleteEnv(t *testing.T) {
	schema := strategicmerge.DefaultSchema()
	originalContainers := []containerSpec{
		{
			Name:  "web",
			Image: "nginx:1.24",
			Env: []envVar{
				{Name: "LOG_LEVEL", Value: "info"},
				{Name: "DEBUG", Value: "true"},
				{Name: "KEEP", Value: "yes"},
			},
		},
		{Name: "sidecar", Image: "log:1", Env: []envVar{{Name: "SIDE", Value: "old"}}},
	}
	modifiedContainers := []containerSpec{
		{
			Name:  "web",
			Image: "nginx:1.26",
			Env: []envVar{
				{Name: "KEEP", Value: "yes"},
				{Name: "LOG_LEVEL", Value: "warn"},
				{Name: "NEW", Value: "x"},
			},
		},
		{Name: "sidecar", Image: "log:1", Env: []envVar{{Name: "SIDE", Value: "old"}}},
	}

	original := deployment(3, originalContainers)
	modified := deployment(3, modifiedContainers)
	current := deployment(3, originalContainers)
	rootSpec(t, current)["replicas"] = 4
	webCurrent := findContainer(t, current, "web")
	webCurrent["env"] = append(webCurrent["env"].([]any), map[string]any{
		"name":  "CONTROLLER",
		"value": "managed",
	})
	podSpec(t, current)["containers"] = append(podSpec(t, current)["containers"].([]any), map[string]any{
		"name":  "injected",
		"image": "controller:1",
	})

	patch := mustCreatePatch(t, original, modified, current, strategicmerge.WithSchema(schema))
	webPatch := patchContainer(t, patch, "web")

	order, ok := webPatch["$setElementOrder/env"].([]any)
	if !ok {
		t.Fatalf("expected env order directive, got %#v", webPatch["$setElementOrder/env"])
	}
	requireEqual(t, order, []any{"KEEP", "LOG_LEVEL", "NEW", "CONTROLLER"})

	envEntries := patchEnvEntries(t, webPatch)
	debugPatch := findPatchEnv(t, envEntries, "DEBUG")
	requireEqual(t, debugPatch["$patch"], "delete")
	requireEqual(t, findPatchEnv(t, envEntries, "LOG_LEVEL")["value"], "warn")
	requireEqual(t, findPatchEnv(t, envEntries, "NEW")["value"], "x")
	for _, entry := range envEntries {
		item := entry.(map[string]any)
		if item["name"] == "CONTROLLER" {
			t.Fatalf("controller-injected env must not be patched: %#v", item)
		}
	}

	applied := mustApplyPatch(t, current, patch, strategicmerge.WithApplySchema(schema))
	webApplied := findContainer(t, applied, "web")
	requireEqual(t, envNames(webApplied), []string{"KEEP", "LOG_LEVEL", "NEW", "CONTROLLER"})
	requireEqual(t, envValueMust(t, webApplied, "LOG_LEVEL"), "warn")
	requireEqual(t, envValueMust(t, webApplied, "NEW"), "x")
	requireEqual(t, envValueMust(t, webApplied, "KEEP"), "yes")
	requireEqual(t, envValueMust(t, webApplied, "CONTROLLER"), "managed")
	if _, exists := envValue(webApplied, "DEBUG"); exists {
		t.Fatal("DEBUG environment variable was not deleted")
	}
	requireEqual(t, containerNames(applied), []string{"web", "sidecar", "injected"})
	requireEqual(t, rootSpec(t, applied)["replicas"], 4)
	requireEqual(t, envValueMust(t, findContainer(t, applied, "sidecar"), "SIDE"), "old")
}

func TestUserDeletionVersusControllerInjectedField(t *testing.T) {
	original := map[string]any{
		"spec": map[string]any{"replicas": 2, "legacy": "remove-me", "kept": "original"},
	}
	modified := map[string]any{
		"spec": map[string]any{"replicas": 2, "kept": "new"},
	}
	current := map[string]any{
		"spec": map[string]any{
			"replicas": 4,
			"legacy":   "remove-me",
			"kept":     "original",
			"injected": map[string]any{"by": "controller"},
		},
	}

	patch := mustCreatePatch(t, original, modified, current)
	specPatch := rootSpec(t, patch)
	removed, exists := specPatch["legacy"]
	requireOK(t, exists, "explicitly deleted field must be present in patch as null/directive")
	requireEqual(t, removed, nil)
	if _, exists := specPatch["injected"]; exists {
		t.Fatalf("current-only injected field must not appear in patch: %#v", specPatch)
	}
	requireEqual(t, specPatch["kept"], "new")
	if _, exists := specPatch["replicas"]; exists {
		t.Fatal("unchanged HPA-managed replicas must not appear in patch")
	}

	applied := mustApplyPatch(t, current, patch)
	specApplied := rootSpec(t, applied)
	if _, exists := specApplied["legacy"]; exists {
		t.Fatal("user-deleted legacy field still exists")
	}
	requireEqual(t, specApplied["replicas"], 4)
	requireEqual(t, specApplied["kept"], "new")
	requireEqual(t, specApplied["injected"], map[string]any{"by": "controller"})
}

func TestDeleteStyleDirectiveRoundTrip(t *testing.T) {
	original := map[string]any{"spec": map[string]any{"old": "value", "keep": "same"}}
	modified := map[string]any{"spec": map[string]any{"keep": "same"}}
	current := map[string]any{"spec": map[string]any{"old": "value", "keep": "same"}}

	patch := mustCreatePatch(t, original, modified, current,
		strategicmerge.WithDeleteStyle(strategicmerge.DeleteStyleDirective),
	)
	oldPatch := rootSpec(t, patch)["old"].(map[string]any)
	requireEqual(t, oldPatch, map[string]any{"$patch": "delete"})

	applied := mustApplyPatch(t, current, patch)
	if _, exists := rootSpec(t, applied)["old"]; exists {
		t.Fatal("directive deletion did not remove field")
	}
}

func TestConcurrentScalarConflictDetectionAndPolicies(t *testing.T) {
	schema := strategicmerge.DefaultSchema()
	original := map[string]any{"spec": map[string]any{"replicas": 3}}
	modified := map[string]any{"spec": map[string]any{"replicas": 6}}
	current := map[string]any{"spec": map[string]any{"replicas": 5}}

	result := mustCompute(t, original, modified, current, strategicmerge.WithSchema(schema))
	if len(result.Conflicts) != 1 {
		t.Fatalf("expected one conflict, got %#v", result.Conflicts)
	}
	conflict := result.Conflicts[0]
	requireEqual(t, conflict.Path, "spec.replicas")
	requireEqual(t, conflict.Kind, strategicmerge.ConflictConcurrentScalar)
	requireEqual(t, conflict.Original, 3)
	requireEqual(t, conflict.Modified, 6)
	requireEqual(t, conflict.Current, 5)

	_, err := strategicmerge.CreateThreeWayMergePatch(original, modified, current, strategicmerge.WithSchema(schema))
	conflictError, ok := strategicmerge.AsConflictError(err)
	requireOK(t, ok, "expected *ConflictError from strict policy")
	requireEqual(t, len(conflictError.Conflicts), 1)

	overwritePatch := mustCreatePatch(t, original, modified, current,
		strategicmerge.WithSchema(schema),
		strategicmerge.WithConflictPolicy(strategicmerge.ConflictPolicyOverwrite),
	)
	requireEqual(t, rootSpec(t, overwritePatch)["replicas"], 6)
	overwritten := mustApplyPatch(t, current, overwritePatch, strategicmerge.WithApplySchema(schema))
	requireEqual(t, rootSpec(t, overwritten)["replicas"], 6)

	keepPatch := mustCreatePatch(t, original, modified, current,
		strategicmerge.WithSchema(schema),
		strategicmerge.WithConflictPolicy(strategicmerge.ConflictPolicyKeepCurrent),
	)
	if specPatch, exists := keepPatch["spec"].(map[string]any); exists {
		if _, replicasExists := specPatch["replicas"]; replicasExists {
			t.Fatalf("keep-current policy must omit conflicting scalar: %#v", keepPatch)
		}
	}
	kept := mustApplyPatch(t, current, keepPatch, strategicmerge.WithApplySchema(schema))
	requireEqual(t, rootSpec(t, kept)["replicas"], 5)
}

func TestJSONDecodedNumbersAreComparable(t *testing.T) {
	var original, modified, current map[string]any
	if err := json.Unmarshal([]byte(`{"spec":{"replicas":3,"image":"nginx:1.24"}}`), &original); err != nil {
		t.Fatal(err)
	}
	if err := json.Unmarshal([]byte(`{"spec":{"replicas":3,"image":"nginx:1.26"}}`), &modified); err != nil {
		t.Fatal(err)
	}
	if err := json.Unmarshal([]byte(`{"spec":{"replicas":5,"image":"nginx:1.24"}}`), &current); err != nil {
		t.Fatal(err)
	}

	patch := mustCreatePatch(t, original, modified, current)
	if _, exists := rootSpec(t, patch)["replicas"]; exists {
		t.Fatal("JSON numeric replicas unchanged by user must be preserved")
	}
	applied := mustApplyPatch(t, current, patch)
	requireEqual(t, rootSpec(t, applied)["replicas"], float64(5))
	requireEqual(t, rootSpec(t, applied)["image"], "nginx:1.26")
}

func envValueMust(t *testing.T, container map[string]any, name string) string {
	t.Helper()
	value, ok := envValue(container, name)
	if !ok {
		t.Fatalf("env %q not found in %#v", name, container)
	}
	return value
}

func TestDeleteWholeMapEmitsFieldNull(t *testing.T) {
	original := map[string]any{
		"spec": map[string]any{
			"config": map[string]any{"a": 1, "b": 2},
			"keep":   "x",
		},
	}
	modified := map[string]any{
		"spec": map[string]any{"keep": "x"},
	}
	current := map[string]any{
		"spec": map[string]any{
			"config": map[string]any{"a": 1, "b": 2},
			"keep":   "x",
		},
	}

	patch := mustCreatePatch(t, original, modified, current)
	specPatch := rootSpec(t, patch)
	configPatch, exists := specPatch["config"]
	requireOK(t, exists, "whole-map deletion must be represented at field level")
	requireEqual(t, configPatch, nil)

	applied := mustApplyPatch(t, current, patch)
	specApplied := rootSpec(t, applied)
	if _, exists := specApplied["config"]; exists {
		t.Fatalf("whole deleted map remains: %#v", specApplied["config"])
	}
	requireEqual(t, specApplied["keep"], "x")
}

func TestDeleteWholeMergeListEmitsFieldDeletion(t *testing.T) {
	schema := strategicmerge.DefaultSchema()
	original := deployment(1, []containerSpec{
		{Name: "a", Image: "a:1"},
		{Name: "b", Image: "b:1"},
	})
	modified := deployment(1, []containerSpec{{Name: "a", Image: "a:1"}})
	delete(podSpec(t, modified), "containers")
	current := deployment(1, []containerSpec{
		{Name: "a", Image: "a:1"},
		{Name: "b", Image: "b:1"},
	})

	patch := mustCreatePatch(t, original, modified, current, strategicmerge.WithSchema(schema))
	podPatch := patch["spec"].(map[string]any)["template"].(map[string]any)["spec"].(map[string]any)
	containersPatch, exists := podPatch["containers"]
	requireOK(t, exists, "whole-list omission must produce a field-level deletion")
	requireEqual(t, containersPatch, nil)
	if _, exists := podPatch["$setElementOrder/containers"]; exists {
		t.Fatalf("whole-list deletion should not also emit item order directive: %#v", podPatch)
	}

	applied := mustApplyPatch(t, current, patch, strategicmerge.WithApplySchema(schema))
	if _, exists := podSpec(t, applied)["containers"]; exists {
		t.Fatal("whole merge list was not removed")
	}
}

func TestDeletedMapConcurrentExternalChangeConflicts(t *testing.T) {
	original := map[string]any{"spec": map[string]any{"config": map[string]any{"a": 1}}}
	modified := map[string]any{"spec": map[string]any{}}
	current := map[string]any{
		"spec": map[string]any{"config": map[string]any{"a": 1, "injected": true}},
	}

	result := mustCompute(t, original, modified, current)
	if len(result.Conflicts) != 1 || result.Conflicts[0].Path != "spec.config" {
		t.Fatalf("expected spec.config deletion/change conflict, got %#v", result.Conflicts)
	}

	overwritePatch := mustCreatePatch(t, original, modified, current,
		strategicmerge.WithConflictPolicy(strategicmerge.ConflictPolicyOverwrite),
	)
	requireEqual(t, rootSpec(t, overwritePatch)["config"], nil)
	overwritten := mustApplyPatch(t, current, overwritePatch)
	if _, exists := rootSpec(t, overwritten)["config"]; exists {
		t.Fatal("overwrite policy must remove concurrently changed map")
	}

	keepPatch := mustCreatePatch(t, original, modified, current,
		strategicmerge.WithConflictPolicy(strategicmerge.ConflictPolicyKeepCurrent),
	)
	if specPatch, exists := keepPatch["spec"].(map[string]any); exists {
		if _, exists := specPatch["config"]; exists {
			t.Fatalf("keep-current policy must omit deleted map: %#v", keepPatch)
		}
	}
	kept := mustApplyPatch(t, current, keepPatch)
	requireEqual(t, rootSpec(t, kept)["config"], map[string]any{"a": 1, "injected": true})
}
