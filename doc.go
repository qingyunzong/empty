// Package strategicmerge implements schema-driven three-way strategic merge
// patch computation and application using only the Go standard library.
//
// The main entry point for patch calculation is CreateThreeWayMergePatch. It
// compares original (last delivered snapshot), modified (new target snapshot),
// and current (live object), while using a Schema registry to choose between
// recursive map merge, atomic replacement, and PatchMergeKey-based list merge.
//
// The generated patch is applied with ApplyPatch. The applier understands the
// strategic directives "$patch: delete", "$patch: replace",
// "$deleteFromPrimitiveList/<field>", and "$setElementOrder/<field-or-key>".
//
// The package is intentionally JSON-like: ordinary values are maps, slices,
// strings, numbers, booleans, and nil. encoding/json decoded objects use
// float64 numbers, while in-memory configuration values may use int; numeric
// equality treats those forms as equal.
package strategicmerge
