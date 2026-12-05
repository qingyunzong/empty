package strategicmerge

import (
	"errors"
	"fmt"
	"strings"
)

// ConflictKind identifies the three-way situation that could not be resolved.
type ConflictKind string

const (
	// ConflictConcurrentScalar means O->M and O->C changed the same scalar.
	ConflictConcurrentScalar ConflictKind = "concurrent-scalar"
	// ConflictDeleteModify means one side deleted a merge-list item and the
	// other side modified it.
	ConflictDeleteModify ConflictKind = "delete-modify"
	// ConflictModifyDelete means one side modified a merge-list item and the
	// other side deleted it.
	ConflictModifyDelete ConflictKind = "modify-delete"
	// ConflictOrder means both sides changed the relative order of retained
	// merge-list elements in incompatible ways.
	ConflictOrder ConflictKind = "concurrent-order"
	// ConflictType means values at a path changed between incompatible JSON types.
	ConflictType ConflictKind = "type-mismatch"
)

// Conflict describes one unresolved or reported three-way conflict.
type Conflict struct {
	Path     string
	Kind     ConflictKind
	Original any
	Modified any
	Current  any
	Message  string
}

func (c Conflict) Error() string {
	var builder strings.Builder
	fmt.Fprintf(&builder, "strategicmerge: three-way conflict at %s (%s)", c.Path, c.Kind)
	if c.Message != "" {
		fmt.Fprintf(&builder, ": %s", c.Message)
	}
	return builder.String()
}

// ConflictError contains all conflicts found by CreateThreeWayMergePatch when
// the configured policy is ConflictPolicyError.
type ConflictError struct {
	Conflicts []Conflict
}

func (e *ConflictError) Error() string {
	if e == nil || len(e.Conflicts) == 0 {
		return "strategicmerge: three-way merge conflict"
	}
	parts := make([]string, 0, len(e.Conflicts))
	for _, conflict := range e.Conflicts {
		parts = append(parts, conflict.Error())
	}
	return strings.Join(parts, "; ")
}

// AsConflictError extracts a *ConflictError from err.
func AsConflictError(err error) (*ConflictError, bool) {
	var conflictError *ConflictError
	if errors.As(err, &conflictError) {
		return conflictError, true
	}
	return nil, false
}
