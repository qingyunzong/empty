// Package hessian implements a compact, security-hardened Hessian 2.0
// encoder and decoder for cross-service serialization gateways.
//
// # Capabilities
//
// The codec round-trips every legal Hessian 2.0 value type:
//
//   - null, boolean, int (32-bit), long (64-bit), double, UTC date
//   - UTF-8 strings with compact, short and 64k-chunked (R/S) encodings
//   - binary data with compact, short and 64k-chunked (A/B) encodings
//   - fixed and variable-length lists, typed or untyped
//   - typed and untyped maps, including non-string Go keys
//   - class definitions ('C') and compact/direct object instances
//   - the full reference ('Q') machinery, preserving shared object identity
//
// # Security model
//
// All wire-driven indices, lengths and slice operations are validated before
// use, so malformed or hostile payloads produce a sentinel error instead of a
// runtime panic:
//
//   - chunk length declarations are bounds-checked against the remaining
//     buffer and against configurable byte/rune quotas
//   - reference indices are checked against allocated slots; forward and
//     self references are rejected, and cycles are rejected unless
//     Config.AllowCycles is explicitly enabled
//   - class-definition indices are checked against the definitions actually
//     seen on the stream (no out-of-range class lookup can panic)
//   - nesting depth, string size, binary size, collection size, reference
//     count and class-definition count are all quota-limited
//   - a recover() guard at the Decode boundary converts any unexpected
//     runtime fault into a regular error
//
// # Decoding APIs
//
// Decode returns the generic any-based representation: int32, int64,
// float64, bool, string, []byte, time.Time, []any, map[any]any or *Object.
// DecodeValues returns a pointer-light Value representation whose dense
// homogeneous scalar lists use pointer-free backing arrays, avoiding GC write
// barriers on numeric-heavy gateway traffic. Both share identical security
// semantics; registered Go struct types (Config.RegisterType) use the
// reflection-based Decode path.
//
// Each Decoder/Encoder instance is single-goroutine by design; independent
// instances are safe to use concurrently, and the package keeps no mutable
// global state.
package hessian
