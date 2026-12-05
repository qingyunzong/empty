package ssa_test

import (
	"errors"
	"fmt"

	"prescreen.local/ps-3367b3bcee/ssa"
)

func ExampleEngine_Apply() {
	engine := ssa.NewEngine(map[string]any{
		"spec": map[string]any{"replicas": 1},
	})

	_, _ = engine.Apply("kubectl", false, map[string]any{
		"spec": map[string]any{"replicas": 2},
	})

	_, err := engine.Apply("hpa-controller", false, map[string]any{
		"spec": map[string]any{"replicas": 3},
	})
	var conflictError *ssa.ConflictError
	if errors.As(err, &conflictError) {
		fmt.Println(conflictError.Conflicts[0].Holders[0])
	}

	result, _ := engine.Apply("hpa-controller", true, map[string]any{
		"spec": map[string]any{"replicas": 4},
	})

	spec := engine.Object()["spec"].(map[string]any)
	fmt.Println(spec["replicas"])
	fmt.Println(result.Transfers[0].From)

	// Output:
	// kubectl
	// 4
	// kubectl
}
