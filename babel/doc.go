// Package babel implements the RFC 8966 Babel routing protocol control plane
// for edge and mesh routers.  It contains a strict big-endian packet/TLV
// codec, 16-bit serial-number arithmetic, Hello-based neighbour quality
// tracking, IHU-derived link costs, Source Table feasibility checks, a
// loop-free distance-vector route selector, and hop-by-hop Seqno Request
// handling with duplicate suppression.
//
// The package uses only the Go standard library.  A Router is single-user and
// not intrinsically goroutine-safe; embed it in the event loop of your choice
// or guard it with a mutex.
package babel
