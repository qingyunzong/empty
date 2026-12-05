package ssa

import (
	"errors"
	"fmt"
	"reflect"
	"strings"
	"sync"
	"testing"
)

func mustApply(t *testing.T, engine *Engine, manager string, force bool, object map[string]any) *ApplyResult {
	t.Helper()
	result, err := engine.Apply(manager, force, object)
	if err != nil {
		t.Fatalf("Apply(%q, force=%v) returned unexpected error: %v", manager, force, err)
	}
	return result
}

func requireConflictError(t *testing.T, err error) *ConflictError {
	t.Helper()
	if err == nil {
		t.Fatal("expected conflict error, got nil")
	}
	var conflictError *ConflictError
	if !errors.As(err, &conflictError) {
		t.Fatalf("expected *ConflictError, got %T: %v", err, err)
	}
	return conflictError
}

func objectAt(t *testing.T, object map[string]any, path ...string) any {
	t.Helper()
	var current any = object
	for _, segment := range path {
		objectMap, ok := current.(map[string]any)
		if !ok {
			t.Fatalf("expected object while navigating %s at %q", strings.Join(path, "/"), segment)
		}
		current, ok = objectMap[segment]
		if !ok {
			t.Fatalf("missing key %q while navigating %s", segment, strings.Join(path, "/"))
		}
	}
	return current
}

func TestFieldSetAlgebraAndStructuredPaths(t *testing.T) {
	nested := MustParsePath("f:spec/f:replicas")
	keyed := MustParsePath(`f:spec/f:containers/k:{"name":"app"}/f:image`)
	valueSet := MustParsePath(`f:spec/f:protocols/v:"tcp"`)

	if got := nested.String(); got != "f:spec/f:replicas" {
		t.Fatalf("nested path rendering = %q", got)
	}
	if got := keyed.String(); got != `f:spec/f:containers/k:{"name":"app"}/f:image` {
		t.Fatalf("keyed path rendering = %q", got)
	}
	if got := valueSet.String(); got != `f:spec/f:protocols/v:"tcp"` {
		t.Fatalf("value-set path rendering = %q", got)
	}

	firstKey := MustParsePath(`k:{"name":"app","port":8080}`)
	secondKey := MustParsePath(`k:{"port":8080,"name":"app"}`)
	if !firstKey.Equal(secondKey) {
		t.Fatalf("key paths should be structurally equal regardless of JSON key order")
	}
	if _, err := ParsePath(`f:bad/k:{`); err == nil {
		t.Fatal("expected invalid key JSON to fail parsing")
	}

	setA := NewFieldSet(nested, keyed)
	setB := NewFieldSet(keyed, valueSet)

	if !setA.Contains(keyed) {
		t.Fatal("setA should contain keyed path")
	}
	if setA.Contains(valueSet) {
		t.Fatal("setA should not contain value-set path")
	}
	if !NewFieldSet(firstKey).Contains(secondKey) {
		t.Fatal("FieldSet should canonicalize equivalent key selectors")
	}

	union := setA.Union(setB)
	if union.Len() != 3 || !union.Contains(nested) || !union.Contains(keyed) || !union.Contains(valueSet) {
		t.Fatalf("Union failed: %s", strings.Join(union.Strings(), ", "))
	}

	intersection := setA.Intersection(setB)
	if intersection.Len() != 1 || !intersection.Contains(keyed) {
		t.Fatalf("Intersection failed: %s", strings.Join(intersection.Strings(), ", "))
	}

	differenceA := setA.Difference(setB)
	if differenceA.Len() != 1 || !differenceA.Contains(nested) || differenceA.Contains(keyed) {
		t.Fatalf("Difference(A,B) failed: %s", strings.Join(differenceA.Strings(), ", "))
	}

	differenceB := setB.Difference(setA)
	if differenceB.Len() != 1 || !differenceB.Contains(valueSet) || differenceB.Contains(keyed) {
		t.Fatalf("Difference(B,A) failed: %s", strings.Join(differenceB.Strings(), ", "))
	}

	if !setA.Union(nil).Equal(setA) {
		t.Fatal("Union with nil should return an equivalent set")
	}
	if setA.Intersection(nil).Len() != 0 {
		t.Fatal("Intersection with nil should be empty")
	}
	if !setA.Difference(nil).Equal(setA) {
		t.Fatal("Difference with nil should preserve receiver")
	}
}

func TestExtractorBuildsNestedKeyAndValuePaths(t *testing.T) {
	object := map[string]any{
		"spec": map[string]any{
			"replicas": 3,
			"containers": []any{
				map[string]any{"name": "app", "image": "nginx:1.27"},
			},
			"protocols": []any{"tcp", "udp"},
		},
	}

	applySet, err := NewExtractor().Extract(object)
	if err != nil {
		t.Fatalf("Extract failed: %v", err)
	}

	expectedPaths := []string{
		"f:spec",
		"f:spec/f:replicas",
		"f:spec/f:containers",
		`f:spec/f:containers/k:{"name":"app"}`,
		`f:spec/f:containers/k:{"name":"app"}/f:name`,
		`f:spec/f:containers/k:{"name":"app"}/f:image`,
		"f:spec/f:protocols",
		`f:spec/f:protocols/v:"tcp"`,
		`f:spec/f:protocols/v:"udp"`,
	}
	for _, expected := range expectedPaths {
		if !applySet.Fields.ContainsString(expected) {
			t.Errorf("ApplySet missing %s; got %s", expected, strings.Join(applySet.Fields.Strings(), ", "))
		}
	}

	if len(applySet.Writes) != 5 {
		t.Fatalf("expected 5 terminal writes, got %d: %#v", len(applySet.Writes), applySet.Writes)
	}

	compositeExtractor := NewExtractor(WithListKey("f:spec/f:ports", "containerPort", "protocol"))
	compositeObject := map[string]any{
		"spec": map[string]any{
			"ports": []any{
				map[string]any{"containerPort": 8080, "protocol": "TCP"},
			},
		},
	}
	compositeSet, err := compositeExtractor.Extract(compositeObject)
	if err != nil {
		t.Fatalf("composite Extract failed: %v", err)
	}
	compositeKey := `f:spec/f:ports/k:{"containerPort":8080,"protocol":"TCP"}`
	if !compositeSet.Fields.ContainsString(compositeKey) {
		t.Fatalf("composite key path missing %s; got %s", compositeKey, strings.Join(compositeSet.Fields.Strings(), ", "))
	}
	if !compositeSet.Fields.ContainsString(compositeKey + "/f:protocol") {
		t.Fatal("composite key child path missing")
	}

	atomicObject := map[string]any{
		"spec": map[string]any{
			"items": []any{map[string]any{"id": "only-id"}},
		},
	}
	atomicSet, err := NewExtractor().Extract(atomicObject)
	if err != nil {
		t.Fatalf("atomic Extract failed: %v", err)
	}
	if !atomicSet.Fields.ContainsString("f:spec/f:items") {
		t.Fatal("atomic list field path should be extracted")
	}
	if atomicSet.Fields.ContainsString(`f:spec/f:items/k:{"id":"only-id"}`) {
		t.Fatal("map list without a recognized key should remain atomic")
	}
}

func TestMultipleControllersEvolveIndependentAndSharedFields(t *testing.T) {
	engine := NewEngine(map[string]any{
		"metadata": map[string]any{
			"name":   "web",
			"labels": map[string]any{"app": "web"},
		},
		"spec": map[string]any{
			"replicas": 1,
			"containers": []any{
				map[string]any{"name": "app", "image": "nginx:1.0"},
			},
		},
	})

	const kubectl = "kubectl"
	const hpa = "hpa-controller"
	const istio = "istio-injector"

	mustApply(t, engine, kubectl, false, map[string]any{
		"metadata": map[string]any{"labels": map[string]any{
			"app":        "web",
			"managed-by": "kubectl",
		}},
		"spec": map[string]any{"containers": []any{
			map[string]any{"name": "app", "image": "nginx:1.27"},
		}},
	})

	mustApply(t, engine, hpa, false, map[string]any{
		"spec": map[string]any{"replicas": 3},
	})

	mustApply(t, engine, istio, false, map[string]any{
		"metadata": map[string]any{
			"labels": map[string]any{"app": "web"},
			"annotations": map[string]any{
				"sidecar.istio.io/inject": "true",
				"revision":                "stable",
			},
		},
	})

	mustApply(t, engine, hpa, false, map[string]any{
		"spec": map[string]any{"replicas": 5},
	})
	mustApply(t, engine, kubectl, false, map[string]any{
		"metadata": map[string]any{"labels": map[string]any{
			"app":        "web",
			"managed-by": "kubectl",
		}},
		"spec": map[string]any{"containers": []any{
			map[string]any{"name": "app", "image": "nginx:1.28"},
		}},
	})
	mustApply(t, engine, istio, false, map[string]any{
		"metadata": map[string]any{
			"labels": map[string]any{"app": "web"},
			"annotations": map[string]any{
				"sidecar.istio.io/inject": "true",
				"revision":                "stable-2",
			},
		},
	})

	object := engine.Object()
	if got := objectAt(t, object, "spec", "replicas"); got != 5 {
		t.Fatalf("hpa replicas = %v, want 5", got)
	}
	imagePath := []string{"spec", "containers"}
	containers := objectAt(t, object, imagePath...).([]any)
	appContainer := containers[0].(map[string]any)
	if appContainer["image"] != "nginx:1.28" {
		t.Fatalf("kubectl image = %v, want nginx:1.28", appContainer["image"])
	}
	if got := objectAt(t, object, "metadata", "labels", "managed-by"); got != "kubectl" {
		t.Fatalf("kubectl label = %v", got)
	}
	if got := objectAt(t, object, "metadata", "annotations", "revision"); got != "stable-2" {
		t.Fatalf("istio annotation revision = %v", got)
	}

	replicasPath := MustParsePath("f:spec/f:replicas")
	imagePathStructured := MustParsePath(`f:spec/f:containers/k:{"name":"app"}/f:image`)
	injectPath := MustParsePath(`f:metadata/f:annotations/f:sidecar.istio.io/inject`)
	appLabelPath := MustParsePath("f:metadata/f:labels/f:app")

	if owners := engine.Owners(replicasPath); !reflect.DeepEqual(owners, []string{hpa}) {
		t.Fatalf("replicas owners = %v, want [%s]", owners, hpa)
	}
	if owners := engine.Owners(imagePathStructured); !reflect.DeepEqual(owners, []string{kubectl}) {
		t.Fatalf("image owners = %v, want [%s]", owners, kubectl)
	}
	if owners := engine.Owners(injectPath); !reflect.DeepEqual(owners, []string{istio}) {
		t.Fatalf("inject annotation owners = %v, want [%s]", owners, istio)
	}
	if owners := engine.Owners(appLabelPath); !reflect.DeepEqual(owners, []string{istio, kubectl}) {
		t.Fatalf("shared app label owners = %v, want [istio-injector kubectl]", owners)
	}
	if !engine.FieldSet(kubectl).Contains(appLabelPath) || !engine.FieldSet(istio).Contains(appLabelPath) {
		t.Fatal("both controllers should retain shared ownership of unchanged app label")
	}
}

func TestDanglingFieldsAutomaticPruneAndSharedRetention(t *testing.T) {
	t.Run("prune unshared nested list fields", func(t *testing.T) {
		engine := NewEngine(map[string]any{})
		first := map[string]any{
			"spec": map[string]any{"containers": []any{
				map[string]any{
					"name":  "app",
					"image": "nginx:1.27",
					"env": []any{
						map[string]any{"name": "A", "value": "1"},
						map[string]any{"name": "B", "value": "2"},
					},
				},
			}},
		}
		mustApply(t, engine, "cleaner", false, first)

		second := map[string]any{
			"spec": map[string]any{"containers": []any{
				map[string]any{
					"name":  "app",
					"image": "nginx:1.28",
					"env": []any{
						map[string]any{"name": "A", "value": "3"},
					},
				},
			}},
		}
		result := mustApply(t, engine, "cleaner", false, second)

		if result.Dangling.Len() != 3 {
			t.Fatalf("dangling count = %d, want 3: %s", result.Dangling.Len(), strings.Join(result.Dangling.Strings(), ", "))
		}
		if len(result.PrunedPaths) != 3 {
			t.Fatalf("pruned paths = %d, want 3", len(result.PrunedPaths))
		}
		for _, report := range result.DanglingReports {
			if report.Action != DanglingPruned || len(report.OtherOwners) != 0 {
				t.Fatalf("unshared dangling path should be pruned: %+v", report)
			}
		}

		removedB := MustParsePath(`f:spec/f:containers/k:{"name":"app"}/f:env/k:{"name":"B"}`)
		if result.Dangling.Contains(removedB) == false {
			t.Fatal("dangling set should contain removed env element B")
		}
		if engine.FieldSet("cleaner").Contains(removedB) {
			t.Fatal("current manager FieldSet should no longer contain removed B locator")
		}

		object := engine.Object()
		containers := objectAt(t, object, "spec", "containers").([]any)
		app := containers[0].(map[string]any)
		if app["image"] != "nginx:1.28" {
			t.Fatalf("image = %v", app["image"])
		}
		env := app["env"].([]any)
		if len(env) != 1 {
			t.Fatalf("env length = %d, want 1: %#v", len(env), env)
		}
		envA := env[0].(map[string]any)
		if envA["name"] != "A" || envA["value"] != "3" {
			t.Fatalf("remaining env = %#v", envA)
		}
	})

	t.Run("retain shared dangling field and remove only owner", func(t *testing.T) {
		engine := NewEngine(map[string]any{
			"spec": map[string]any{"shared": "yes", "exclusive-a": "a", "exclusive-b": "b"},
		})
		sharedPath := MustParsePath("f:spec/f:shared")

		mustApply(t, engine, "owner-a", false, map[string]any{
			"spec": map[string]any{"shared": "yes", "exclusive-a": "a"},
		})
		mustApply(t, engine, "owner-b", false, map[string]any{
			"spec": map[string]any{"shared": "yes", "exclusive-b": "b"},
		})

		result := mustApply(t, engine, "owner-a", false, map[string]any{
			"spec": map[string]any{"exclusive-a": "a2"},
		})

		if result.Dangling.Len() != 1 || !result.Dangling.Contains(sharedPath) {
			t.Fatalf("expected only shared path dangling, got %s", strings.Join(result.Dangling.Strings(), ", "))
		}
		if len(result.RetainedShared) != 1 {
			t.Fatalf("expected one retained shared path, got %d", len(result.RetainedShared))
		}
		report := result.DanglingReports[0]
		if report.Action != DanglingRetainedShared {
			t.Fatalf("action = %q, want %q", report.Action, DanglingRetainedShared)
		}
		if !reflect.DeepEqual(report.OtherOwners, []string{"owner-b"}) {
			t.Fatalf("other owners = %v, want [owner-b]", report.OtherOwners)
		}

		object := engine.Object()
		spec := objectAt(t, object, "spec").(map[string]any)
		if spec["shared"] != "yes" {
			t.Fatalf("shared value was pruned: %#v", spec["shared"])
		}
		if spec["exclusive-a"] != "a2" {
			t.Fatalf("exclusive-a = %v, want a2", spec["exclusive-a"])
		}
		if owners := engine.Owners(sharedPath); !reflect.DeepEqual(owners, []string{"owner-b"}) {
			t.Fatalf("shared path owners after relinquish = %v, want [owner-b]", owners)
		}
		if engine.FieldSet("owner-a").Contains(sharedPath) {
			t.Fatal("owner-a should no longer own shared dangling path")
		}
		if !engine.FieldSet("owner-b").Contains(sharedPath) {
			t.Fatal("owner-b should retain shared path ownership")
		}
	})
}

func TestScalarLeafDanglingIsPruned(t *testing.T) {
	engine := NewEngine(map[string]any{
		"spec": map[string]any{"replicas": 2, "keep": "initial"},
	})
	manager := "scalar-manager"

	mustApply(t, engine, manager, false, map[string]any{
		"spec": map[string]any{"replicas": 2},
	})
	result := mustApply(t, engine, manager, false, map[string]any{
		"spec": map[string]any{"keep": "updated"},
	})

	replicasPath := MustParsePath("f:spec/f:replicas")
	if result.Dangling.Len() != 1 || !result.Dangling.Contains(replicasPath) {
		t.Fatalf("expected replicas dangling, got %s", strings.Join(result.Dangling.Strings(), ", "))
	}
	if len(result.PrunedPaths) != 1 || !result.PrunedPaths[0].Equal(replicasPath) {
		t.Fatalf("pruned paths = %+v", result.PrunedPaths)
	}
	spec := objectAt(t, engine.Object(), "spec").(map[string]any)
	if _, exists := spec["replicas"]; exists {
		t.Fatalf("replicas was not pruned: %#v", spec)
	}
	if spec["keep"] != "updated" {
		t.Fatalf("keep = %v, want updated", spec["keep"])
	}
	if engine.FieldSet(manager).Contains(replicasPath) {
		t.Fatal("manager should no longer own pruned scalar leaf")
	}
}

func TestValueSetDanglingElementIsPruned(t *testing.T) {
	engine := NewEngine(map[string]any{"spec": map[string]any{}})
	manager := "set-manager"

	mustApply(t, engine, manager, false, map[string]any{
		"spec": map[string]any{"protocols": []any{"tcp", "udp"}},
	})
	result := mustApply(t, engine, manager, false, map[string]any{
		"spec": map[string]any{"protocols": []any{"tcp"}},
	})

	udpPath := MustParsePath(`f:spec/f:protocols/v:"udp"`)
	tcpPath := MustParsePath(`f:spec/f:protocols/v:"tcp"`)
	if !result.Dangling.Contains(udpPath) || result.Dangling.Contains(tcpPath) {
		t.Fatalf("unexpected dangling set: %s", strings.Join(result.Dangling.Strings(), ", "))
	}
	protocols := objectAt(t, engine.Object(), "spec", "protocols").([]any)
	if !reflect.DeepEqual(protocols, []any{"tcp"}) {
		t.Fatalf("protocols = %#v, want [tcp]", protocols)
	}
	if !engine.FieldSet(manager).Contains(tcpPath) || engine.FieldSet(manager).Contains(udpPath) {
		t.Fatal("manager ownership should match retained value set")
	}
}

func TestAtomicListPolicyExtractsWholeList(t *testing.T) {
	extractor := NewExtractor(WithAtomicList("f:spec/f:tags"))
	applySet, err := extractor.Extract(map[string]any{
		"spec": map[string]any{"tags": []any{"a", "b"}},
	})
	if err != nil {
		t.Fatalf("Extract failed: %v", err)
	}
	if !applySet.Fields.ContainsString("f:spec/f:tags") {
		t.Fatal("atomic list field should be present")
	}
	if applySet.Fields.ContainsString(`f:spec/f:tags/v:"a"`) {
		t.Fatal("atomic list must not extract value-set elements")
	}
	if len(applySet.Writes) != 1 {
		t.Fatalf("expected one atomic write, got %d", len(applySet.Writes))
	}
}

func TestConflictAtomicRejectionAndForceOwnershipTransfer(t *testing.T) {
	path := MustParsePath("f:spec/f:replicas")
	engine := NewEngine(map[string]any{"spec": map[string]any{"replicas": 1}})

	mustApply(t, engine, "kubectl", false, map[string]any{
		"spec": map[string]any{"replicas": 2},
	})

	failed, err := engine.Apply("hpa-controller", false, map[string]any{
		"spec": map[string]any{"replicas": 3},
	})
	if failed != nil {
		t.Fatalf("failed Apply returned result: %+v", failed)
	}
	conflictError := requireConflictError(t, err)
	if len(conflictError.Conflicts) != 1 {
		t.Fatalf("conflict count = %d, want 1", len(conflictError.Conflicts))
	}
	conflict := conflictError.Conflicts[0]
	if conflict.PathString != path.String() {
		t.Fatalf("conflict path = %q, want %q", conflict.PathString, path.String())
	}
	if !reflect.DeepEqual(conflict.Holders, []string{"kubectl"}) {
		t.Fatalf("holders = %v, want [kubectl]", conflict.Holders)
	}
	if conflict.Current != 2 || conflict.Proposed != 3 {
		t.Fatalf("conflict values current=%v proposed=%v, want 2 and 3", conflict.Current, conflict.Proposed)
	}
	if !strings.Contains(conflictError.Error(), "f:spec/f:replicas") || !strings.Contains(conflictError.Error(), "kubectl") {
		t.Fatalf("conflict error should include path and holder: %v", conflictError)
	}

	object := engine.Object()
	if got := objectAt(t, object, "spec", "replicas"); got != 2 {
		t.Fatalf("object changed after rejected apply: replicas=%v, want 2", got)
	}
	if owners := engine.Owners(path); !reflect.DeepEqual(owners, []string{"kubectl"}) {
		t.Fatalf("owners after rejection = %v, want [kubectl]", owners)
	}
	if managers := engine.Managers(); len(managers) != 1 || managers[0] != "kubectl" {
		t.Fatalf("failed applicant must not create manager state: %v", managers)
	}

	result := mustApply(t, engine, "hpa-controller", true, map[string]any{
		"spec": map[string]any{"replicas": 4},
	})
	if got := objectAt(t, engine.Object(), "spec", "replicas"); got != 4 {
		t.Fatalf("force apply replicas = %v, want 4", got)
	}
	if owners := engine.Owners(path); !reflect.DeepEqual(owners, []string{"hpa-controller"}) {
		t.Fatalf("owners after force = %v, want [hpa-controller]", owners)
	}
	if engine.FieldSet("kubectl").Contains(path) {
		t.Fatal("conflict path should be stripped from former holder")
	}
	if !engine.FieldSet("hpa-controller").Contains(path) {
		t.Fatal("current manager should own transferred path")
	}
	if len(result.Transfers) != 1 {
		t.Fatalf("transfers = %d, want 1: %+v", len(result.Transfers), result.Transfers)
	}
	transfer := result.Transfers[0]
	if transfer.From != "kubectl" || transfer.To != "hpa-controller" || !transfer.Path.Equal(path) {
		t.Fatalf("unexpected transfer: %+v", transfer)
	}

	managedFields := engine.ManagedFields()
	if len(managedFields) != 2 {
		t.Fatalf("managedFields entries = %d, want 2", len(managedFields))
	}
	rawManaged := engine.Object()["metadata"].(map[string]any)["managedFields"].([]any)
	if len(rawManaged) != 2 {
		t.Fatalf("rendered managedFields = %d entries", len(rawManaged))
	}
}

func TestForceTransferRemovesPathFromAllSharedHolders(t *testing.T) {
	path := MustParsePath("f:spec/f:mode")
	engine := NewEngine(map[string]any{"spec": map[string]any{"mode": "auto"}})

	mustApply(t, engine, "holder-a", false, map[string]any{"spec": map[string]any{"mode": "auto"}})
	mustApply(t, engine, "holder-b", false, map[string]any{"spec": map[string]any{"mode": "auto"}})

	_, err := engine.Apply("new-manager", false, map[string]any{"spec": map[string]any{"mode": "manual"}})
	conflictError := requireConflictError(t, err)
	if !reflect.DeepEqual(conflictError.Conflicts[0].Holders, []string{"holder-a", "holder-b"}) {
		t.Fatalf("expected both shared holders, got %+v", conflictError.Conflicts[0].Holders)
	}

	result := mustApply(t, engine, "new-manager", true, map[string]any{"spec": map[string]any{"mode": "manual"}})
	if owners := engine.Owners(path); !reflect.DeepEqual(owners, []string{"new-manager"}) {
		t.Fatalf("owners after force = %v", owners)
	}
	for _, holder := range []string{"holder-a", "holder-b"} {
		if engine.FieldSet(holder).Contains(path) {
			t.Fatalf("%s should lose forced path", holder)
		}
	}
	if len(result.Transfers) != 2 {
		t.Fatalf("expected two transfers, got %d", len(result.Transfers))
	}
	if got := objectAt(t, engine.Object(), "spec", "mode"); got != "manual" {
		t.Fatalf("mode = %v, want manual", got)
	}
}

func TestEngineLoadsKubernetesStyleManagedFields(t *testing.T) {
	initial := map[string]any{
		"metadata": map[string]any{
			"name": "app",
			"managedFields": []any{
				map[string]any{
					"manager":    "kubectl",
					"operation":  "Apply",
					"apiVersion": "apps/v1",
					"fieldsV1": map[string]any{
						"f:spec": map[string]any{
							".":          map[string]any{},
							"f:replicas": map[string]any{},
						},
					},
				},
			},
		},
		"spec": map[string]any{"replicas": 2},
	}
	engine := NewEngine(initial)
	path := MustParsePath("f:spec/f:replicas")
	if owners := engine.Owners(path); !reflect.DeepEqual(owners, []string{"kubectl"}) {
		t.Fatalf("loaded owners = %v, want [kubectl]", owners)
	}
	if !engine.FieldSet("kubectl").Contains(MustParsePath("f:spec")) {
		t.Fatal("dot marker should retain ownership of the parent f:spec path")
	}
	if engine.FieldSet("kubectl").ContainsString("f:.") {
		t.Fatal("dot marker must not be parsed as an ordinary f:. field")
	}

	_, err := engine.Apply("hpa-controller", false, map[string]any{"spec": map[string]any{"replicas": 3}})
	requireConflictError(t, err)

	mustApply(t, engine, "hpa-controller", true, map[string]any{"spec": map[string]any{"replicas": 3}})

	renderedEntries := engine.Object()["metadata"].(map[string]any)["managedFields"].([]any)
	var hpaFieldsV1 map[string]any
	for _, rawEntry := range renderedEntries {
		entry := rawEntry.(map[string]any)
		if entry["manager"] == "hpa-controller" {
			hpaFieldsV1 = entry["fieldsV1"].(map[string]any)
		}
	}
	specNode := hpaFieldsV1["f:spec"].(map[string]any)
	if _, exists := specNode["."]; !exists {
		t.Fatalf("rendered parent path should include the '.' self marker: %#v", specNode)
	}

	roundTrip := NewEngine(engine.Object())
	if owners := roundTrip.Owners(path); !reflect.DeepEqual(owners, []string{"hpa-controller"}) {
		t.Fatalf("managedFields round-trip owners = %v, want [hpa-controller]", owners)
	}
}

func TestEngineConcurrentIndependentApplies(t *testing.T) {
	engine := NewEngine(map[string]any{"spec": map[string]any{}})
	const managers = 4
	const iterations = 50

	var waitGroup sync.WaitGroup
	for managerIndex := 0; managerIndex < managers; managerIndex++ {
		manager := fmt.Sprintf("controller-%d", managerIndex)
		waitGroup.Add(1)
		go func(index int, name string) {
			defer waitGroup.Done()
			for iteration := 0; iteration < iterations; iteration++ {
				payload := map[string]any{
					"spec": map[string]any{
						fmt.Sprintf("field-%d", index): iteration,
					},
				}
				if _, err := engine.Apply(name, false, payload); err != nil {
					t.Errorf("concurrent Apply(%s, %d) failed: %v", name, iteration, err)
					return
				}
			}
		}(managerIndex, manager)
	}
	waitGroup.Wait()

	for managerIndex := 0; managerIndex < managers; managerIndex++ {
		manager := fmt.Sprintf("controller-%d", managerIndex)
		path := MustParsePath(fmt.Sprintf("f:spec/f:field-%d", managerIndex))
		if !engine.FieldSet(manager).Contains(path) {
			t.Fatalf("%s missing final ownership of %s", manager, path)
		}
		if owners := engine.Owners(path); !reflect.DeepEqual(owners, []string{manager}) {
			t.Fatalf("%s path owners = %v", manager, owners)
		}
		if got := objectAt(t, engine.Object(), "spec", fmt.Sprintf("field-%d", managerIndex)); got != iterations-1 {
			t.Fatalf("field-%d = %v, want %d", managerIndex, got, iterations-1)
		}
	}
}
