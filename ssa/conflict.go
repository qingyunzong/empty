package ssa

import (
	"fmt"
	"strings"
)

// Conflict describes one changed path that is currently owned by another manager.
type Conflict struct {
	// Path is the structured conflicting field path.
	Path FieldPath
	// PathString is the canonical SSA rendering of Path.
	PathString string
	// Holders are all managers that currently own the path, excluding the applicant.
	Holders []string
	// Current is the online value before the rejected or forced apply.
	Current any
	// Proposed is the value submitted by the applicant.
	Proposed any
}

// Error renders a single conflict in a stable, operator-readable form.
func (c Conflict) Error() string {
	return fmt.Sprintf("ssa conflict at %s: current value %v is owned by %s; submit with force=true to transfer ownership",
		c.PathString, c.Current, strings.Join(c.Holders, ", "))
}

// ConflictError is returned atomically when a non-forced apply encounters one
// or more ownership conflicts. The engine state is unchanged when this error is
// returned.
type ConflictError struct {
	Conflicts []Conflict
}

func (e *ConflictError) Error() string {
	if e == nil || len(e.Conflicts) == 0 {
		return "ssa: apply conflict"
	}
	lines := make([]string, 0, len(e.Conflicts)+1)
	lines = append(lines, fmt.Sprintf("ssa: apply rejected with %d conflict(s):", len(e.Conflicts)))
	for index, conflict := range e.Conflicts {
		lines = append(lines, fmt.Sprintf("  %d. %s", index+1, conflict.Error()))
	}
	return strings.Join(lines, "\n")
}
