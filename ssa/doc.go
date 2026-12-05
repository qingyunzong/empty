// Package ssa implements Kubernetes Server-Side Apply field-set algebra and
// multi-manager ownership arbitration using only the Go standard library.
//
// A structured FieldPath is a sequence of f: field segments, k: associative
// list key segments and v: primitive set value segments. FieldSet provides
// set union, intersection, difference and containment over canonical paths.
//
// Engine.Apply extracts each partial object into an ApplySet, reconciles the
// applicant's previous ownership against the new set, prunes unshared dangling
// fields, detects value-changing ownership conflicts, and optionally transfers
// conflicting ownership when force is true.
package ssa
