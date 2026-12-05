package strategicmerge_test

import (
	"reflect"
	"testing"

	strategicmerge "prescreen.local/ps-32a4c6474a"
)

type envVar struct {
	Name  string
	Value string
}

type containerSpec struct {
	Name  string
	Image string
	Env   []envVar
	Args  []string
}

func envList(envs []envVar) []any {
	result := make([]any, 0, len(envs))
	for _, item := range envs {
		result = append(result, map[string]any{"name": item.Name, "value": item.Value})
	}
	return result
}

func stringList(values []string) []any {
	result := make([]any, 0, len(values))
	for _, value := range values {
		result = append(result, value)
	}
	return result
}

func deployment(replicas int, containers []containerSpec) map[string]any {
	containerList := make([]any, 0, len(containers))
	for _, container := range containers {
		item := map[string]any{
			"name":  container.Name,
			"image": container.Image,
		}
		if len(container.Env) > 0 {
			item["env"] = envList(container.Env)
		}
		if len(container.Args) > 0 {
			item["args"] = stringList(container.Args)
		}
		containerList = append(containerList, item)
	}
	return map[string]any{
		"apiVersion": "apps/v1",
		"kind":       "Deployment",
		"metadata": map[string]any{
			"name": "web",
			"labels": map[string]any{
				"app": "web",
			},
		},
		"spec": map[string]any{
			"replicas": replicas,
			"selector": map[string]any{
				"matchLabels": map[string]any{"app": "web"},
			},
			"template": map[string]any{
				"metadata": map[string]any{
					"labels": map[string]any{"app": "web"},
				},
				"spec": map[string]any{
					"containers": containerList,
				},
			},
		},
	}
}

func mustCreatePatch(t *testing.T, original, modified, current map[string]any, options ...strategicmerge.Option) map[string]any {
	t.Helper()
	patch, err := strategicmerge.CreateThreeWayMergePatch(original, modified, current, options...)
	if err != nil {
		t.Fatalf("CreateThreeWayMergePatch returned error: %v", err)
	}
	if patch == nil {
		t.Fatal("CreateThreeWayMergePatch returned nil patch")
	}
	return patch
}

func mustCompute(t *testing.T, original, modified, current map[string]any, options ...strategicmerge.Option) *strategicmerge.ThreeWayResult {
	t.Helper()
	result, err := strategicmerge.ComputeThreeWayMerge(original, modified, current, options...)
	if err != nil {
		t.Fatalf("ComputeThreeWayMerge returned error: %v", err)
	}
	return result
}

func mustApplyPatch(t *testing.T, current, patch map[string]any, options ...strategicmerge.ApplyOption) map[string]any {
	t.Helper()
	result, err := strategicmerge.ApplyPatch(current, patch, options...)
	if err != nil {
		t.Fatalf("ApplyPatch returned error: %v", err)
	}
	return result
}

func requireEqual(t *testing.T, got, want any) {
	t.Helper()
	if !reflect.DeepEqual(got, want) {
		t.Fatalf("values differ:\n got: %#v\nwant: %#v", got, want)
	}
}

func requireOK(t *testing.T, condition bool, message string) {
	t.Helper()
	if !condition {
		t.Fatal(message)
	}
}

func rootSpec(t *testing.T, object map[string]any) map[string]any {
	t.Helper()
	spec, ok := object["spec"].(map[string]any)
	if !ok {
		t.Fatalf("object has no map spec: %#v", object)
	}
	return spec
}

func podSpec(t *testing.T, object map[string]any) map[string]any {
	t.Helper()
	spec := rootSpec(t, object)
	template, ok := spec["template"].(map[string]any)
	if !ok {
		t.Fatalf("spec.template is not a map: %#v", spec["template"])
	}
	pod, ok := template["spec"].(map[string]any)
	if !ok {
		t.Fatalf("spec.template.spec is not a map: %#v", template["spec"])
	}
	return pod
}

func containers(t *testing.T, object map[string]any) []any {
	t.Helper()
	list, ok := podSpec(t, object)["containers"].([]any)
	if !ok {
		t.Fatalf("containers is not []any: %#v", podSpec(t, object)["containers"])
	}
	return list
}

func findContainer(t *testing.T, object map[string]any, name string) map[string]any {
	t.Helper()
	for _, element := range containers(t, object) {
		container, ok := element.(map[string]any)
		if !ok {
			continue
		}
		if container["name"] == name {
			return container
		}
	}
	t.Fatalf("container %q not found", name)
	return nil
}

func containerNames(object map[string]any) []string {
	result := make([]string, 0)
	for _, element := range containersForTest(object) {
		if container, ok := element.(map[string]any); ok {
			if name, ok := container["name"].(string); ok {
				result = append(result, name)
			}
		}
	}
	return result
}

func containersForTest(object map[string]any) []any {
	spec := object["spec"].(map[string]any)
	template := spec["template"].(map[string]any)
	pod := template["spec"].(map[string]any)
	return pod["containers"].([]any)
}

func envNames(container map[string]any) []string {
	result := make([]string, 0)
	env, ok := container["env"].([]any)
	if !ok {
		return result
	}
	for _, element := range env {
		if item, ok := element.(map[string]any); ok {
			if name, ok := item["name"].(string); ok {
				result = append(result, name)
			}
		}
	}
	return result
}

func envValue(container map[string]any, name string) (string, bool) {
	for _, element := range container["env"].([]any) {
		item := element.(map[string]any)
		if item["name"] == name {
			value, ok := item["value"].(string)
			return value, ok
		}
	}
	return "", false
}

func patchContainer(t *testing.T, patch map[string]any, name string) map[string]any {
	t.Helper()
	spec := patch["spec"].(map[string]any)
	template := spec["template"].(map[string]any)
	pod := template["spec"].(map[string]any)
	list := pod["containers"].([]any)
	for _, element := range list {
		item := element.(map[string]any)
		if item["name"] == name {
			return item
		}
	}
	t.Fatalf("patch container %q not found in %#v", name, list)
	return nil
}

func patchEnvEntries(t *testing.T, containerPatch map[string]any) []any {
	t.Helper()
	env, ok := containerPatch["env"].([]any)
	if !ok {
		t.Fatalf("container patch has no env list: %#v", containerPatch)
	}
	return env
}

func findPatchEnv(t *testing.T, entries []any, name string) map[string]any {
	t.Helper()
	for _, element := range entries {
		item := element.(map[string]any)
		if item["name"] == name {
			return item
		}
	}
	t.Fatalf("patch env %q not found in %#v", name, entries)
	return nil
}
