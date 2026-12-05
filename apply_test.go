package strategicmerge_test

import (
	"encoding/json"
	"testing"

	strategicmerge "prescreen.local/ps-32a4c6474a"
)

func TestApplyPatchNullDeletesField(t *testing.T) {
	current := map[string]any{"spec": map[string]any{"keep": "yes", "remove": "no"}}
	patch := map[string]any{"spec": map[string]any{"remove": nil}}

	applied := mustApplyPatch(t, current, patch)
	spec := rootSpec(t, applied)
	if _, exists := spec["remove"]; exists {
		t.Fatal("null patch value must delete field")
	}
	requireEqual(t, spec["keep"], "yes")
}

func TestApplyPatchDeleteDirectiveWholeField(t *testing.T) {
	current := map[string]any{"spec": map[string]any{"keep": "yes", "remove": "no"}}
	patch := map[string]any{
		"spec": map[string]any{"remove": map[string]any{"$patch": "delete"}},
	}

	applied := mustApplyPatch(t, current, patch)
	spec := rootSpec(t, applied)
	if _, exists := spec["remove"]; exists {
		t.Fatal("$patch: delete must remove whole field")
	}
	requireEqual(t, spec["keep"], "yes")
}

func TestApplyPatchDeleteAssociativeListItem(t *testing.T) {
	schema := strategicmerge.DefaultSchema()
	current := deployment(1, []containerSpec{
		{Name: "web", Image: "nginx:1.0"},
		{Name: "sidecar", Image: "log:1"},
	})
	patch := map[string]any{
		"spec": map[string]any{
			"template": map[string]any{
				"spec": map[string]any{
					"containers": []any{
						map[string]any{"name": "web", "$patch": "delete"},
					},
				},
			},
		},
	}

	applied := mustApplyPatch(t, current, patch, strategicmerge.WithApplySchema(schema))
	requireEqual(t, containerNames(applied), []string{"sidecar"})
}

func TestApplyPatchDeleteWholeListDirectiveEntry(t *testing.T) {
	schema := strategicmerge.DefaultSchema()
	current := deployment(1, []containerSpec{
		{Name: "web", Image: "nginx:1.0"},
		{Name: "sidecar", Image: "log:1"},
	})
	patch := map[string]any{
		"spec": map[string]any{
			"template": map[string]any{
				"spec": map[string]any{
					"containers": []any{
						map[string]any{"$patch": "delete"},
					},
				},
			},
		},
	}

	applied := mustApplyPatch(t, current, patch, strategicmerge.WithApplySchema(schema))
	pod := podSpec(t, applied)
	if _, exists := pod["containers"]; exists {
		t.Fatalf("list-level $patch: delete must remove entire containers list: %#v", pod["containers"])
	}
}

func TestApplyPatchDoesNotMutateInputs(t *testing.T) {
	current := deployment(1, []containerSpec{{Name: "web", Image: "old"}})
	patch := map[string]any{
		"spec": map[string]any{
			"template": map[string]any{
				"spec": map[string]any{
					"containers": []any{
						map[string]any{"name": "web", "image": "new"},
					},
				},
			},
		},
	}

	originalCurrentJSON, err := json.Marshal(current)
	if err != nil {
		t.Fatal(err)
	}
	originalPatchJSON, err := json.Marshal(patch)
	if err != nil {
		t.Fatal(err)
	}

	applied := mustApplyPatch(t, current, patch)
	requireEqual(t, findContainer(t, applied, "web")["image"], "new")

	currentJSON, err := json.Marshal(current)
	if err != nil {
		t.Fatal(err)
	}
	patchJSON, err := json.Marshal(patch)
	if err != nil {
		t.Fatal(err)
	}
	requireEqual(t, string(currentJSON), string(originalCurrentJSON))
	requireEqual(t, string(patchJSON), string(originalPatchJSON))
}

func TestApplyPatchReplaceAssociativeList(t *testing.T) {
	schema := strategicmerge.DefaultSchema()
	current := deployment(1, []containerSpec{
		{Name: "old-a", Image: "a:1"},
		{Name: "old-b", Image: "b:1"},
	})
	patch := map[string]any{
		"spec": map[string]any{
			"template": map[string]any{
				"spec": map[string]any{
					"containers": []any{
						map[string]any{"$patch": "replace"},
						map[string]any{"name": "new", "image": "new:1"},
					},
				},
			},
		},
	}

	applied := mustApplyPatch(t, current, patch, strategicmerge.WithApplySchema(schema))
	requireEqual(t, containerNames(applied), []string{"new"})
	requireEqual(t, findContainer(t, applied, "new")["image"], "new:1")
}

func TestApplyPatchReplaceMapDirectiveWithValue(t *testing.T) {
	current := map[string]any{
		"config": map[string]any{"old": "value", "nested": map[string]any{"keep": true}},
	}
	patch := map[string]any{
		"config": map[string]any{
			"$patch": "replace",
			"value":  map[string]any{"new": "value"},
		},
	}

	applied := mustApplyPatch(t, current, patch)
	requireEqual(t, applied["config"], map[string]any{"new": "value"})
}

func TestApplyDeleteFromPrimitiveList(t *testing.T) {
	schema := strategicmerge.DefaultSchema()
	current := deployment(1, []containerSpec{{
		Name:  "web",
		Image: "nginx:1.0",
		Args:  []string{"--debug", "--keep", "-x"},
	}})
	patch := map[string]any{
		"spec": map[string]any{
			"template": map[string]any{
				"spec": map[string]any{
					"containers": []any{
						map[string]any{
							"name":                          "web",
							"$deleteFromPrimitiveList/args": []any{"--debug", "-x"},
						},
					},
				},
			},
		},
	}

	applied := mustApplyPatch(t, current, patch, strategicmerge.WithApplySchema(schema))
	web := findContainer(t, applied, "web")
	requireEqual(t, web["args"], []any{"--keep"})
}

func TestSetElementOrderStableReorderAndRetention(t *testing.T) {
	schema := strategicmerge.DefaultSchema()
	current := deployment(1, []containerSpec{
		{Name: "a", Image: "a:1"},
		{Name: "b", Image: "b:1"},
		{Name: "c", Image: "c:1"},
	})
	patch := map[string]any{
		"spec": map[string]any{
			"template": map[string]any{
				"spec": map[string]any{
					"containers": []any{
						map[string]any{"name": "b"},
						map[string]any{"name": "a"},
					},
					"$setElementOrder/containers": []any{"b", "a"},
				},
			},
		},
	}

	applied := mustApplyPatch(t, current, patch, strategicmerge.WithApplySchema(schema))
	requireEqual(t, containerNames(applied), []string{"b", "a", "c"})
	for _, name := range []string{"a", "b", "c"} {
		container := findContainer(t, applied, name)
		requireEqual(t, container["image"], name+":1")
	}
}

func TestSetElementOrderAcceptsMergeKeySuffix(t *testing.T) {
	schema := strategicmerge.DefaultSchema()
	current := deployment(1, []containerSpec{
		{Name: "a", Image: "a:1"},
		{Name: "b", Image: "b:1"},
		{Name: "c", Image: "c:1"},
	})
	patch := map[string]any{
		"spec": map[string]any{
			"template": map[string]any{
				"spec": map[string]any{
					"$setElementOrder/name": []any{"c", "a", "b"},
				},
			},
		},
	}

	applied := mustApplyPatch(t, current, patch, strategicmerge.WithApplySchema(schema))
	requireEqual(t, containerNames(applied), []string{"c", "a", "b"})
}

func TestSetElementOrderInsideEnvList(t *testing.T) {
	schema := strategicmerge.DefaultSchema()
	current := deployment(1, []containerSpec{{
		Name:  "web",
		Image: "web:1",
		Env: []envVar{
			{Name: "A", Value: "1"},
			{Name: "B", Value: "2"},
			{Name: "C", Value: "3"},
		},
	}})
	patch := map[string]any{
		"spec": map[string]any{
			"template": map[string]any{
				"spec": map[string]any{
					"containers": []any{
						map[string]any{
							"name":                 "web",
							"$setElementOrder/env": []any{"C", "A"},
						},
					},
				},
			},
		},
	}

	applied := mustApplyPatch(t, current, patch, strategicmerge.WithApplySchema(schema))
	requireEqual(t, envNames(findContainer(t, applied, "web")), []string{"C", "A", "B"})
}
